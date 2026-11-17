#define _GNU_SOURCE
/* Virtual filesystem: a flat list of named in-memory files (no directories).
 * Faithful C port of BizHawk waterboxhost src/fs/{mod.rs,regular_file.rs,empty_read.rs,
 * sys_out.rs}. Preloaded /dev/stdin (empty), /dev/stdout, /dev/stderr.
 *
 * Opens are HANDLES with their own positions: a read-only mount may be open
 * any number of times at once (a multi-disc drive legitimately holds every
 * disc open), while a WRITABLE mount stays single-open - concurrent write
 * positions would be a determinism riddle nothing needs solved. File
 * descriptors are the lowest free number, so allocation is deterministic.
 *
 * A read-only mount may also be a file ON THE HOST'S DISK rather than a copy
 * in memory (F_HOST, mb_fs_mount_path). That is not an optimisation: a PS2
 * disc is over four gigabytes and a copy of it is four gigabytes the machine
 * did not need, on top of however many the caller made getting it here. The
 * bytes a guest reads are the same either way, so nothing about the machine
 * changes - and a read-only file has nothing to save, so a savestate does not
 * change either. Writable mounts stay in memory: they are memory cards and
 * save files, they are small, and their contents belong to the machine.
 *
 * The one exception is a writable file ON THE HOST'S DISK (F_HOST_OUT,
 * mb_fs_mount_path_writable), for a guest that is not a machine being played
 * but a job whose result is a file: a core's tool that decompresses a game
 * writes gigabytes, and those go to the disk as they are written instead of
 * waiting in memory for the unmount. Such a file is in no savestate, as no
 * writable file's bytes are. */
#include "minibox_internal.h"
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif
#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/* KStat: exact layout from BizHawk waterboxhost src/syscall_defs.rs (Linux x86-64). */
typedef struct {
	uint64_t st_dev, st_ino, st_nlink;
	uint32_t st_mode, st_uid, st_gid, __pad0;
	uint64_t st_rdev;
	int64_t  st_size, st_blksize, st_blocks;
	int64_t  st_atime_sec, st_atime_nsec, st_mtime_sec, st_mtime_nsec, st_ctime_sec, st_ctime_nsec;
	int64_t  __unused0, __unused1, __unused2;
} kstat;

#define S_IFREG 0100000u
#define S_IFIFO 0010000u
#define S_IRUGO 0000444u
#define S_IWUGO 0000222u
#define O_ACCMODE 0010000003
#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR   2
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

typedef enum { F_EMPTY, F_SYSOUT, F_REGULAR, F_HOST, F_HOST_OUT } file_kind;
typedef struct {
	char *name;
	file_kind kind;
	FILE *sysout;      /* F_SYSOUT */
	FILE *host;        /* F_HOST, F_HOST_OUT: the file on the host's disk */
	uint8_t *data;     /* F_REGULAR */
	size_t len, cap;
	bool writable;     /* F_REGULAR, F_HOST_OUT (always) */
} mounted_file;

typedef struct {
	int fd;
	size_t file;       /* index into fs->files */
	size_t pos;
} open_handle;

struct mb_fs {
	mounted_file *files; size_t n, cap;
	open_handle *hs; size_t hn, hcap;
	/* staging for F_HOST reads: the kernel writes here, the CPU copies from
	 * here into the guest. See mb_fs_read for why that indirection is required
	 * rather than merely tidy. One buffer for the whole filesystem, because
	 * there is one thread and a read finishes before the next begins. */
	uint8_t bounce[64 * 1024];
	/* The last of what the guest said on stdout and stderr, kept for the
	 * moment it dies. A guest's own last words - a Rust panic's "panicked at",
	 * an allocation that failed - go to a stderr that a GUI process does not
	 * have, so they are lost exactly when they are the whole diagnosis. A ring
	 * of the newest bytes costs a memcpy per write and is read only by the
	 * fatal paths (mb_host_diag_guest_output). Host memory, so no savestate
	 * carries it and it cannot change the machine. */
	char sysout_tail[16 * 1024];
	uint64_t sysout_total;   /* every byte ever written to stdout and stderr */
	size_t tail_at;      /* where the next byte goes */
	bool tail_wrapped;   /* the ring is full: the oldest byte is at tail_at */
	/* Answer as Linux does (guest kit revision 2, MACHINE-SPEC "Guest kit
	 * revisions"): EBADF for a descriptor that is not open, ESPIPE for
	 * seeking a stream, and a seek past the end allowed, where a read gives
	 * end of file. A core built before keeps the answers it was built
	 * against, so its movies replay. */
	bool linux_answers;
};

void mb_fs_set_linux_answers(mb_fs *fs, bool on) { fs->linux_answers = on; }
static int not_open(const mb_fs *fs, int before) { return fs->linux_answers ? -EBADF : before; }

/* 64-bit seek and tell, spelled for each host.
 *
 * mingw's off_t is FOUR BYTES: fseeko there silently cannot reach past 2GB,
 * which is the exact size this whole mechanism exists to handle, on the exact
 * platform where nothing in the Linux gates would notice. _fseeki64 is the
 * one that works, and MSVC's runtime is what a mingw build links anyway. */
#if defined(_WIN32)
static int seek64(FILE *f, int64_t off, int whence) { return _fseeki64(f, off, whence); }
static int64_t tell64(FILE *f) { return _ftelli64(f); }
#else
static int seek64(FILE *f, int64_t off, int whence) { return fseeko(f, (off_t)off, whence); }
static int64_t tell64(FILE *f) { return (int64_t)ftello(f); }
#endif

/* A host path arrives as UTF-8 (the engine's convention on every platform).
 * On Windows fopen reads it in the ANSI code page, so a name with a letter
 * outside it - "Broderbund" with its o-slash, most of Europe's file names -
 * opens nothing and says ENOENT for a file that is right there. The wide
 * open is the one that reads UTF-8 as what it is. */
static FILE *open_read(const char *path) {
#if defined(_WIN32)
	int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
	if (n <= 0) { errno = ENOENT; return NULL; }
	wchar_t *wide = malloc((size_t)n * sizeof(wchar_t));
	if (!wide) { errno = ENOMEM; return NULL; }
	MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, n);
	FILE *fp = _wfopen(wide, L"rb");
	free(wide);
	return fp;
#else
	return fopen(path, "rb");
#endif
}

/* the file on the disk, for reading and writing: emptied ("w+b"), or kept
 * and written at its end ("a+b") */
static FILE *open_host(const char *path, bool append) {
#if defined(_WIN32)
	int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
	if (n <= 0) return NULL;
	wchar_t *wide = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
	if (!wide) return NULL;
	MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, n);
	FILE *f = _wfopen(wide, append ? L"a+b" : L"w+b");
	free(wide);
	return f;
#else
	return fopen(path, append ? "a+b" : "w+b");
#endif
}
static FILE *open_write(const char *path) { return open_host(path, false); }

static bool host_file(const mounted_file *f) { return f->kind == F_HOST || f->kind == F_HOST_OUT; }
static bool has_bytes(const mounted_file *f) { return f->kind == F_REGULAR || host_file(f); }

static mounted_file *add(mb_fs *fs) {
	if (fs->n == fs->cap) { fs->cap = fs->cap ? fs->cap * 2 : 8; fs->files = realloc(fs->files, fs->cap * sizeof(mounted_file)); }
	mounted_file *f = &fs->files[fs->n++];
	memset(f, 0, sizeof(*f));
	return f;
}

static open_handle *handle_by_fd(mb_fs *fs, int fd) {
	for (size_t i = 0; i < fs->hn; i++) if (fs->hs[i].fd == fd) return &fs->hs[i];
	return NULL;
}

static bool file_is_open(mb_fs *fs, size_t file) {
	for (size_t i = 0; i < fs->hn; i++) if (fs->hs[i].file == file) return true;
	return false;
}

/* lowest free descriptor - deterministic for a deterministic call sequence */
static open_handle *handle_add(mb_fs *fs, size_t file) {
	int fd = 0;
	while (handle_by_fd(fs, fd)) fd++;
	if (fs->hn == fs->hcap) { fs->hcap = fs->hcap ? fs->hcap * 2 : 8; fs->hs = realloc(fs->hs, fs->hcap * sizeof(open_handle)); }
	open_handle *h = &fs->hs[fs->hn++];
	h->fd = fd; h->file = file; h->pos = 0;
	return h;
}

mb_fs *mb_fs_new(void) {
	mb_fs *fs = calloc(1, sizeof(mb_fs));
	mounted_file *f;
	f = add(fs); f->name = strdup("/dev/stdin");  f->kind = F_EMPTY;
	f = add(fs); f->name = strdup("/dev/stdout"); f->kind = F_SYSOUT; f->sysout = stdout;
	f = add(fs); f->name = strdup("/dev/stderr"); f->kind = F_SYSOUT; f->sysout = stderr;
	handle_add(fs, 0); /* fd 0 */
	handle_add(fs, 1); /* fd 1 */
	handle_add(fs, 2); /* fd 2 */
	return fs;
}

void mb_fs_free(mb_fs *fs) {
	if (!fs) return;
	for (size_t i = 0; i < fs->n; i++) {
		free(fs->files[i].name);
		free(fs->files[i].data);
		if (host_file(&fs->files[i]) && fs->files[i].host) fclose(fs->files[i].host);
	}
	free(fs->files); free(fs->hs); free(fs);
}

static mounted_file *by_name(mb_fs *fs, const char *name) {
	for (size_t i = 0; i < fs->n; i++) if (strcmp(fs->files[i].name, name) == 0) return &fs->files[i];
	return NULL;
}

int mb_fs_mount(mb_fs *fs, const char *name, const uint8_t *data, size_t len, bool writable) {
	if (by_name(fs, name)) return -EEXIST;
	mounted_file *f = add(fs);
	f->name = strdup(name); f->kind = F_REGULAR; f->writable = writable;
	f->len = f->cap = len; f->data = malloc(len ? len : 1);
	if (len) memcpy(f->data, data, len);
	return 0;
}

/* Mounts a host file read-only, without reading it. The length is taken once,
 * here, and is what the guest is told and held to: a file that changes under a
 * running machine is the caller's mistake, and letting the size drift would
 * turn it into a nondeterminism nobody could see. */
int mb_fs_mount_path(mb_fs *fs, const char *name, const char *path) {
	if (by_name(fs, name)) return -EEXIST;
	FILE *fp = open_read(path);
	if (!fp) return -ENOENT;
	if (seek64(fp, 0, SEEK_END) != 0) { fclose(fp); return -EIO; }
	int64_t end = tell64(fp);
	if (end < 0) { fclose(fp); return -EIO; }
	mounted_file *f = add(fs);
	f->name = strdup(name); f->kind = F_HOST; f->writable = false;
	f->host = fp; f->len = f->cap = (size_t)end; f->data = NULL;
	return 0;
}

/* Mounts a host file for writing (see the header): created empty, or emptied
 * when it is there. Single-open, as every writable file is. */
int mb_fs_mount_path_writable(mb_fs *fs, const char *name, const char *path) {
	if (by_name(fs, name)) return -EEXIST;
	FILE *fp = open_write(path);
	if (!fp) return -ENOENT;
	mounted_file *f = add(fs);
	f->name = strdup(name); f->kind = F_HOST_OUT; f->writable = true;
	f->host = fp; f->len = f->cap = 0; f->data = NULL;
	return 0;
}

/* The same, the file kept as it is and every write made at its end: a log a
 * core adds to after every frame, handed to it again each time (issue 610).
 * The guest sees the file as empty, and what it writes goes after what is there. */
int mb_fs_mount_path_appending(mb_fs *fs, const char *name, const char *path) {
	if (by_name(fs, name)) return -EEXIST;
	FILE *fp = open_host(path, true);
	if (!fp) return -ENOENT;
	mounted_file *f = add(fs);
	f->name = strdup(name); f->kind = F_HOST_OUT; f->writable = true;
	f->host = fp; f->len = f->cap = 0; f->data = NULL;
	return 0;
}

int mb_fs_unmount(mb_fs *fs, const char *name, uint8_t **out_data, size_t *out_len) {
	for (size_t i = 0; i < fs->n; i++) {
		if (strcmp(fs->files[i].name, name) == 0) {
			mounted_file *f = &fs->files[i];
			if (!has_bytes(f)) return -EINVAL;   /* permanent (stdio) */
			if (file_is_open(fs, i)) return -EBUSY;      /* still open */
			if (host_file(f)) {
				/* nothing to hand back: the bytes are on the disk */
				if (out_data) { *out_data = NULL; *out_len = 0; }
				if (fclose(f->host) != 0 && f->kind == F_HOST_OUT) {
					/* what was written did not all reach the disk */
					free(f->name);
					memmove(&fs->files[i], &fs->files[i+1], (fs->n - i - 1) * sizeof(mounted_file));
					fs->n--;
					for (size_t j = 0; j < fs->hn; j++) if (fs->hs[j].file > i) fs->hs[j].file--;
					return -EIO;
				}
			}
			else if (out_data) { *out_data = f->data; *out_len = f->len; } else free(f->data);
			free(f->name);
			memmove(&fs->files[i], &fs->files[i+1], (fs->n - i - 1) * sizeof(mounted_file));
			fs->n--;
			/* handles index into the files array; later entries just moved */
			for (size_t j = 0; j < fs->hn; j++) if (fs->hs[j].file > i) fs->hs[j].file--;
			return 0;
		}
	}
	return -ENOENT;
}

mb_sword mb_fs_open(mb_fs *fs, const char *name, int flags) {
	mounted_file *f = by_name(fs, name);
	if (!f) return -ENOENT;
	size_t idx = (size_t)(f - fs->files);
	/* writable files stay single-open; read-only mounts may be opened many
	 * times, each open with its own position */
	if (has_bytes(f) && f->writable && file_is_open(fs, idx)) return -EACCES;
	bool can_read = f->kind != F_SYSOUT;
	bool can_write = (f->kind == F_SYSOUT) || (has_bytes(f) && f->writable);
	switch (flags & O_ACCMODE) {
		case O_RDONLY: if (!can_read) return -EACCES; break;
		case O_WRONLY: if (!can_write) return -EACCES; break;
		case O_RDWR:   if (!can_read || !can_write) return -EACCES; break;
		default: return -EINVAL;
	}
	return handle_add(fs, idx)->fd;
}

/* dup(2): a second descriptor on what `fd` has open (chimera#148 - Dolphin
 * copies a disc image's reader, which dups its descriptor, when a Triforce
 * game's image is loaded into the media board's DIMM).
 *
 * One difference from POSIX, deliberately: the new descriptor gets its own
 * position, starting where the old one is, rather than SHARING it. Handles
 * here have always carried their own positions (see the header), and a
 * shared one would be a second kind of handle for no caller that needs it -
 * the readers that dup read with an explicit offset. A writable file stays
 * single-open, as mb_fs_open keeps it, so dup refuses one. */
mb_sword mb_fs_dup(mb_fs *fs, int fd) {
	open_handle *h = handle_by_fd(fs, fd);
	if (!h) return -EBADF;
	const size_t file = h->file, pos = h->pos;
	mounted_file *f = &fs->files[file];
	if (has_bytes(f) && f->writable) return -EACCES;
	open_handle *d = handle_add(fs, file);   /* may move fs->hs: h is stale */
	d->pos = pos;
	return d->fd;
}

mb_sword mb_fs_close(mb_fs *fs, int fd) {
	open_handle *h = handle_by_fd(fs, fd);
	if (!h) return -EBADF;
	*h = fs->hs[--fs->hn]; /* order does not matter; fds identify handles */
	return 0;
}

/* The open files, for states and deltas (2026-10-18): which descriptor has
 * which file open, and where in it. A descriptor names a file by its mount
 * name, not its place in the list: the set of mounts at a load is the same
 * (section 6's file-set rule) but need not be in the same order. Written in
 * descriptor order, so the same machine writes the same bytes. */
int mb_fs_save_handles(const mb_fs *fs, mb_write_cb w, uintptr_t ud) {
	const uint32_t n = (uint32_t)fs->hn;
	if (w(ud, (const uint8_t *)&n, 4) < 0) return -1;
	int last = -1;
	for (uint32_t k = 0; k < n; k++) {
		const open_handle *next = NULL;
		for (size_t i = 0; i < fs->hn; i++)
			if (fs->hs[i].fd > last && (!next || fs->hs[i].fd < next->fd)) next = &fs->hs[i];
		if (!next) return -1;
		last = next->fd;
		const char *name = fs->files[next->file].name;
		const uint32_t len = (uint32_t)strlen(name);
		const int32_t fd = next->fd;
		const uint64_t pos = next->pos;
		if (w(ud, (const uint8_t *)&fd, 4) < 0 || w(ud, (const uint8_t *)&pos, 8) < 0
			|| w(ud, (const uint8_t *)&len, 4) < 0 || w(ud, (const uint8_t *)name, len) < 0) return -1;
	}
	return 0;
}

static int read_all(mb_read_cb r, uintptr_t ud, void *d, size_t n) {
	uint8_t *p = (uint8_t *)d;
	while (n) { intptr_t g = r(ud, p, n); if (g <= 0) return -1; p += g; n -= (size_t)g; }
	return 0;
}

/* The table mb_fs_save_handles wrote, in place of this one: 0. When a file it
 * names is not mounted here (a disc renamed since, say), the table is left as
 * it is, which is what every state did before 2026-10-18, and the answer is 1
 * - refusing would come after the memory was already replaced. -1 when the
 * record is not one. */
int mb_fs_load_handles(mb_fs *fs, mb_read_cb r, uintptr_t ud) {
	uint32_t n;
	if (read_all(r, ud, &n, 4) || n > 65536) return -1;
	open_handle *hs = (open_handle *)calloc(n ? n : 1, sizeof(open_handle));
	if (!hs) return -1;
	char name[4096];
	int last = -1;
	for (uint32_t k = 0; k < n; k++) {
		int32_t fd; uint64_t pos; uint32_t len;
		if (read_all(r, ud, &fd, 4) || read_all(r, ud, &pos, 8) || read_all(r, ud, &len, 4)
			|| fd <= last || len >= sizeof(name) || read_all(r, ud, name, len)) { free(hs); return -1; }
		name[len] = '\0';
		mounted_file *f = by_name(fs, name);
		if (!f) {
			fprintf(stderr, "miniBox: the state has \"%s\" open, which is not mounted here;"
			        " the open files are left as they are\n", name);
			free(hs);
			/* the rest of the record still has to be read past */
			for (k++; k < n; k++) {
				int32_t fd2; uint64_t pos2; uint32_t len2;
				if (read_all(r, ud, &fd2, 4) || read_all(r, ud, &pos2, 8) || read_all(r, ud, &len2, 4)
					|| len2 >= sizeof(name) || read_all(r, ud, name, len2)) return -1;
			}
			return 1;
		}
		last = fd;
		hs[k].fd = fd;
		hs[k].file = (size_t)(f - fs->files);
		/* a writable file may be shorter than when the state was taken; a
		 * position past the end is kept, as the guest's own, once a seek may
		 * put one there (linux_answers), and a read there is end of file */
		hs[k].pos = pos < f->len || fs->linux_answers ? (size_t)pos : f->len;
	}
	free(fs->hs);
	fs->hs = hs; fs->hn = n; fs->hcap = n ? n : 1;
	return 0;
}

/* How many bytes a read of n on fd will write into the guest's buffer: what is
 * left of the file, or nothing. The buffer is checked for that much, as Linux
 * faults only on the bytes it actually copies. */
size_t mb_fs_read_avail(mb_fs *fs, int fd, size_t n) {
	open_handle *h = handle_by_fd(fs, fd);
	if (!h) return 0;
	const mounted_file *f = &fs->files[h->file];
	if (!has_bytes(f)) return 0;
	const size_t left = h->pos < f->len ? f->len - h->pos : 0;
	return n < left ? n : left;
}

mb_sword mb_fs_read(mb_fs *fs, int fd, uint8_t *buf, size_t n) {
	open_handle *h = handle_by_fd(fs, fd);
	if (!h) return not_open(fs, -ENOENT);
	mounted_file *f = &fs->files[h->file];
	if (f->kind == F_EMPTY) return 0;
	if (f->kind == F_SYSOUT) return -EBADF;
	/* past the end (a seek may go there): end of file */
	size_t avail = h->pos < f->len ? f->len - h->pos : 0, take = n < avail ? n : avail;
	if (host_file(f)) {
		/* The handle's position is the guest's; the host file's own position is
		 * shared between every handle on it, so it is set from ours each time
		 * rather than trusted.
		 *
		 * THE BOUNCE BUFFER IS NOT AN OPTIMISATION. `buf` is GUEST memory, and
		 * guest pages are mapped read-only until something writes to them - the
		 * write fault is how this host knows a page became dirty and belongs in
		 * a savestate. A CPU store faults and is caught; a KERNEL write to the
		 * same address does not, it just returns EFAULT. So a read big enough
		 * for stdio to hand the guest's pointer straight to read(2) comes back
		 * short, the guest gets fewer bytes than it asked for, and the machine
		 * quietly diverges. (It did: PCSX2's EE RAM differed from its native
		 * reference in 5778 bytes.) Reading into host memory and copying with
		 * the CPU keeps every guest write a guest write. */
		if (take == 0) return 0;
		if (seek64(f->host, (int64_t)h->pos, SEEK_SET) != 0) return -EIO;
		size_t done = 0;
		while (done < take) {
			size_t want = take - done;
			if (want > sizeof fs->bounce) want = sizeof fs->bounce;
			size_t got = fread(fs->bounce, 1, want, f->host);
			if (got == 0) {
				if (ferror(f->host)) { clearerr(f->host); return done ? (mb_sword)done : -EIO; }
				break;   /* end of file, which the length said could not happen */
			}
			memcpy(buf + done, fs->bounce, got);
			done += got;
		}
		h->pos += done;
		return (mb_sword)done;
	}
	memcpy(buf, f->data + h->pos, take); h->pos += take;
	return (mb_sword)take;
}

static void sysout_remember(mb_fs *fs, const uint8_t *buf, size_t n) {
	const size_t cap = sizeof fs->sysout_tail;
	fs->sysout_total += n;
	if (n >= cap) {   /* more than the ring holds: only its end survives */
		memcpy(fs->sysout_tail, buf + (n - cap), cap);
		fs->tail_at = 0;
		fs->tail_wrapped = true;
		return;
	}
	size_t first = cap - fs->tail_at;
	if (first > n) first = n;
	memcpy(fs->sysout_tail + fs->tail_at, buf, first);
	if (n > first) {
		memcpy(fs->sysout_tail, buf + first, n - first);
		fs->tail_at = n - first;
		fs->tail_wrapped = true;
	} else {
		fs->tail_at += first;
		if (fs->tail_at == cap) { fs->tail_at = 0; fs->tail_wrapped = true; }
	}
}

/* The newest bytes the guest wrote to stdout/stderr, oldest first, at most
 * `cap` of them. */
uint64_t mb_fs_sysout_total(const mb_fs *fs) { return fs->sysout_total; }

size_t mb_fs_sysout_since(const mb_fs *fs, uint64_t mark, char *out, size_t cap) {
	if (mark >= fs->sysout_total) return 0;
	const uint64_t since = fs->sysout_total - mark;
	return mb_fs_sysout_tail(fs, out, since < cap ? (size_t)since : cap);
}

size_t mb_fs_sysout_tail(const mb_fs *fs, char *out, size_t cap) {
	const size_t size = sizeof fs->sysout_tail;
	const size_t have = fs->tail_wrapped ? size : fs->tail_at;
	const size_t take = have < cap ? have : cap;
	const size_t oldest = fs->tail_wrapped ? fs->tail_at : 0;
	const size_t skip = have - take;   /* a short window keeps the NEWEST */
	for (size_t i = 0; i < take; i++) out[i] = fs->sysout_tail[(oldest + skip + i) % size];
	return take;
}

/* The core log: a copy of everything any guest writes to stdout and stderr,
 * into a file the frontend chose, while it asks for one (wbx_set_output_file).
 * The host's own stderr is nowhere in a GUI process on Windows, so without
 * this a core's log reaches nobody. Process-wide, not per host: a frontend
 * runs one machine at a time and must not lose the log across a reboot.
 * Flushed per write, because the log is wanted most when the process dies.
 * Host-side only: the guest sees the same write either way. */
static FILE *g_output_copy;
static atomic_flag g_output_lock = ATOMIC_FLAG_INIT;

static void output_lock(void) { while (atomic_flag_test_and_set_explicit(&g_output_lock, memory_order_acquire)) { } }
static void output_unlock(void) { atomic_flag_clear_explicit(&g_output_lock, memory_order_release); }

static void output_copy(const uint8_t *buf, size_t n) {
	output_lock();
	if (g_output_copy) {
		fwrite(buf, 1, n, g_output_copy);   /* host errors swallowed, as for stderr */
		fflush(g_output_copy);
	}
	output_unlock();
}

int mb_set_output_file(const char *path) {
	FILE *f = NULL;
	if (path && *path) {
#if defined(_WIN32)
		int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
		if (n <= 0) return -ENOENT;
		wchar_t *wide = malloc((size_t)n * sizeof(wchar_t));
		if (!wide) return -ENOMEM;
		MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, n);
		f = _wfopen(wide, L"ab");
		free(wide);
#else
		f = fopen(path, "ab");
#endif
		if (!f) return -(errno ? errno : EIO);
	}
	output_lock();
	FILE *old = g_output_copy;
	g_output_copy = f;
	output_unlock();
	if (old) fclose(old);
	return 0;
}

/* n bytes of a guest's buffer into a host file at `at`. Reading guest memory
 * is safe for the kernel (only its WRITES into guest pages go unseen, see
 * mb_fs_read), so the buffer goes to fwrite as it is. A gap left by writing
 * past the end reads as zeros, as the host's own file system makes it. */
static mb_sword host_write(mounted_file *f, const uint8_t *buf, size_t n, size_t at) {
	if (seek64(f->host, (int64_t)at, SEEK_SET) != 0) return -EIO;
	if (fwrite(buf, 1, n, f->host) != n) { clearerr(f->host); return -ENOSPC; }
	if (at + n > f->len) f->len = at + n;
	return (mb_sword)n;
}

mb_sword mb_fs_write(mb_fs *fs, int fd, const uint8_t *buf, size_t n) {
	open_handle *h = handle_by_fd(fs, fd);
	if (!h) return not_open(fs, -ENOENT);
	mounted_file *f = &fs->files[h->file];
	if (f->kind == F_SYSOUT) {
		fwrite(buf, 1, n, f->sysout);   /* host errors swallowed */
		sysout_remember(fs, buf, n);
		output_copy(buf, n);
		return (mb_sword)n;
	}
	if (f->kind == F_EMPTY || !f->writable) return -EBADF;
	size_t newpos = h->pos + n;
	if (newpos < h->pos) return -EFBIG;
	if (f->kind == F_HOST_OUT) {
		const mb_sword wrote = host_write(f, buf, n, h->pos);
		if (wrote > 0) h->pos += (size_t)wrote;
		return wrote;
	}
	if (newpos > f->cap) {
		uint8_t *grown = realloc(f->data, newpos);
		if (!grown) return -ENOSPC;
		f->data = grown; f->cap = newpos;
	}
	/* written past the end after a seek there: the gap reads as zeros */
	if (h->pos > f->len) memset(f->data + f->len, 0, h->pos - f->len);
	memcpy(f->data + h->pos, buf, n);
	h->pos = newpos;
	if (newpos > f->len) f->len = newpos;
	return (mb_sword)n;
}

/* pwrite(2): n bytes at `offset`, the handle's own position untouched. Past
 * the end is allowed, as it is everywhere, and the gap reads as zeros. A
 * descriptor that is not open is EBADF - which is the whole of what the call
 * that brought this here needed (chimera issue #185: a Triforce game wrote
 * its IC card through a file it had failed to open, fd -1). */
mb_sword mb_fs_pwrite(mb_fs *fs, int fd, const uint8_t *buf, size_t n, mb_sword offset) {
	open_handle *h = handle_by_fd(fs, fd);
	if (!h) return -EBADF;
	mounted_file *f = &fs->files[h->file];
	if (f->kind == F_SYSOUT) return -ESPIPE;
	if ((f->kind != F_REGULAR && f->kind != F_HOST_OUT) || !f->writable) return -EBADF;
	if (offset < 0) return -EINVAL;
	if (n == 0) return 0;   /* nothing written is nothing grown, wherever it points */
	const size_t at = (size_t)offset, end = at + n;
	if (end < at) return -EFBIG;
	if (f->kind == F_HOST_OUT) return host_write(f, buf, n, at);
	if (end > f->cap) {
		uint8_t *grown = realloc(f->data, end);
		if (!grown) return -ENOSPC;
		f->data = grown; f->cap = end;
	}
	if (at > f->len) memset(f->data + f->len, 0, at - f->len);
	memcpy(f->data + at, buf, n);
	if (end > f->len) f->len = end;
	return (mb_sword)n;
}

mb_sword mb_fs_seek(mb_fs *fs, int fd, mb_sword offset, int whence) {
	open_handle *h = handle_by_fd(fs, fd);
	if (!h) return not_open(fs, -EINVAL);
	mounted_file *f = &fs->files[h->file];
	if (!has_bytes(f)) return fs->linux_answers ? -ESPIPE : -EINVAL;
	mb_sword newpos;
	switch (whence) {
		case SEEK_SET: newpos = offset; break;
		case SEEK_CUR: newpos = (mb_sword)h->pos + offset; break;
		case SEEK_END: newpos = (mb_sword)f->len + offset; break;
		default: return -EINVAL;
	}
	if (newpos < 0 || (!fs->linux_answers && newpos > (mb_sword)f->len)) return -EINVAL;
	h->pos = (size_t)newpos;
	return newpos;
}

static void fill_stat(kstat *s, bool can_read, bool can_write, bool can_seek, int64_t length) {
	memset(s, 0, sizeof(*s));
	s->st_dev = 1; s->st_ino = 1; s->st_nlink = 0;
	uint32_t mode = 0;
	if (can_read) mode |= S_IRUGO;
	if (can_write) mode |= S_IWUGO;
	mode |= can_seek ? S_IFREG : S_IFIFO;
	s->st_mode = mode;
	s->st_size = can_seek ? length : 0;
	s->st_blksize = 4096;
	s->st_blocks = (s->st_size + 511) / 512;
	s->st_atime_sec = s->st_mtime_sec = s->st_ctime_sec = 1262304000000LL;
	s->st_atime_nsec = s->st_mtime_nsec = s->st_ctime_nsec = 500000000LL;
}

static mb_sword stat_file(mounted_file *f, kstat *s) {
	if (f->kind == F_SYSOUT) fill_stat(s, false, true, false, 0);
	else if (f->kind == F_EMPTY) fill_stat(s, true, false, false, 0);
	else fill_stat(s, true, f->writable, true, (int64_t)f->len);   /* F_HOST: writable is false, F_HOST_OUT true */
	return 0;
}

mb_sword mb_fs_stat_name(mb_fs *fs, const char *name, void *ks) {
	mounted_file *f = by_name(fs, name); if (!f) return -ENOENT; return stat_file(f, (kstat *)ks);
}
/* Is there a name like this at all? readlink asks, so it can tell a name that
 * is here and is not a link (EINVAL) from one that is not here (ENOENT),
 * without filling in a stat that nobody wants. */
bool mb_fs_exists(mb_fs *fs, const char *name) { return by_name(fs, name) != NULL; }
mb_sword mb_fs_stat_fd(mb_fs *fs, int fd, void *ks) {
	open_handle *h = handle_by_fd(fs, fd); if (!h) return not_open(fs, -ENOENT); return stat_file(&fs->files[h->file], (kstat *)ks);
}
/* fsync/fdatasync/syncfs: there is nothing to flush - a mounted file lives in
 * host memory, and what reaches a host file is written when it is unmounted -
 * so the only answer that can differ is whether the descriptor is open. A
 * file written to the host's disk hands what it holds to the host. */
mb_sword mb_fs_sync_fd(mb_fs *fs, int fd) {
	open_handle *h = handle_by_fd(fs, fd);
	if (!h) return -EBADF;
	mounted_file *f = &fs->files[h->file];
	if (f->kind == F_HOST_OUT && fflush(f->host) != 0) return -EIO;
	return 0;
}
mb_sword mb_fs_truncate_name(mb_fs *fs, const char *name, mb_sword size) {
	mounted_file *f = by_name(fs, name);
	if (!f) return -ENOENT;
	if (f->kind == F_HOST_OUT && size >= 0) {
		if (fflush(f->host) != 0) return -EIO;
#if defined(_WIN32)
		if (_chsize_s(_fileno(f->host), (__int64)size) != 0) return -EIO;
#else
		if (ftruncate(fileno(f->host), (off_t)size) != 0) return -EIO;
#endif
		f->len = f->cap = (size_t)size;
		for (size_t j = 0; j < fs->hn; j++) {
			if (&fs->files[fs->hs[j].file] == f && fs->hs[j].pos > f->len) fs->hs[j].pos = f->len;
		}
		return 0;
	}
	if (f->kind != F_REGULAR || !f->writable || size < 0) return -EBADF;
	uint8_t *data = realloc(f->data, size ? (size_t)size : 1);
	if (!data) return -ENOMEM;
	/* a file made longer reads as zeros past its old end, as on any system;
	 * the bytes realloc brought were the host's heap, different every run */
	if ((size_t)size > f->len) memset(data + f->len, 0, (size_t)size - f->len);
	f->data = data;
	f->len = f->cap = (size_t)size;
	for (size_t j = 0; j < fs->hn; j++) {
		if (&fs->files[fs->hs[j].file] == f && fs->hs[j].pos > f->len) fs->hs[j].pos = f->len;
	}
	return 0;
}
mb_sword mb_fs_truncate_fd(mb_fs *fs, int fd, mb_sword size) {
	open_handle *h = handle_by_fd(fs, fd); if (!h) return not_open(fs, -ENOENT); return mb_fs_truncate_name(fs, fs->files[h->file].name, size);
}
