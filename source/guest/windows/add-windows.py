#!/usr/bin/env python3
"""Adds the miniBox kit's ready-made windows (waterbox_windows.h) to a core's
package as it is staged: those the core can offer, by the exports its
core.wbx has; their QML under windows/kit/, their texts into each of the
package's language tables, and their declarations to waterbox.config's
"windows" (Chimera issue 610: Chimera knows no core tool; a core's windows
are its own).

usage: add-windows.py <staging folder>

The folder holds core.wbx, waterbox.config and languages/ as the package will.
A core.wbx that does not answer for windows (no WindowRequest, so no
WBX_WINDOWS_IMPLEMENTATION in any of its files) while it has a tool's exports
is refused: its windows would be declared and never answer. It prints what it
added, and exits 0.
"""
import json
import os
import shutil
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))

# each ready-made window: its id, its QML, its menu text, and the exports it
# needs, as waterbox_windows.h's *_have say: a tuple is alternatives (any one
# will do), a list inside it exports that must all be there
WINDOWS = [
	("kit.savedata", "SaveData.qml", "kit.savedata.menu",
	 ["GetSaveDataFileCount", "GetSaveDataFileName", "GetSaveDataFileSize",
	  ("GetSaveDataFileBuffer", ["ReadSaveDataFile", "GetSaveDataScratch"])]),
	("kit.registers", "Registers.qml", "kit.registers.menu", ["GetRegisterCount", "GetRegisterName", "GetRegisterValue"]),
	("kit.trace", "TraceLogger.qml", "kit.trace.menu", ["TraceSetEnabled", "TraceGetLineCount", "TraceGetBuffer", "TraceClear"]),
	("kit.surfaces", "Surfaces.qml", "kit.surfaces.menu",
	 ["GetSurfaceCount", "GetSurfaceName", "GetSurfaceWidth", "GetSurfaceHeight", "RenderSurface"]),
]


def exported(path):
	"""the names an ELF64 file defines globally (its symbol table)"""
	data = open(path, "rb").read()
	if data[:4] != b"\x7fELF" or data[4] != 2:
		sys.exit("add-windows: %s is not a 64-bit ELF file" % path)
	end = "<" if data[5] == 1 else ">"
	shoff, = struct.unpack_from(end + "Q", data, 0x28)
	shentsize, shnum = struct.unpack_from(end + "HH", data, 0x3A)
	sections = [struct.unpack_from(end + "IIQQQQIIQQ", data, shoff + i * shentsize) for i in range(shnum)]
	names = set()
	for s in sections:
		if s[1] != 2:  # SHT_SYMTAB
			continue
		strtab = sections[s[6]]
		for at in range(s[4], s[4] + s[5], 24):
			name, info, _other, shndx = struct.unpack_from(end + "IBBH", data, at)
			binding = info >> 4
			if shndx != 0 and binding in (1, 2):  # defined, GLOBAL or WEAK
				n = data[strtab[4] + name:data.index(b"\0", strtab[4] + name)].decode()
				names.add(n)
	return names


def offered(names, needs):
	def there(option):
		return all(n in names for n in option) if isinstance(option, list) else option in names
	return all(any(there(o) for o in (need if isinstance(need, tuple) else (need,))) for need in needs)


def main():
	if len(sys.argv) != 2:
		sys.exit(__doc__)
	staging = sys.argv[1]
	names = exported(os.path.join(staging, "core.wbx"))
	chosen = [w for w in WINDOWS if offered(names, w[3])]
	if not chosen:
		print("add-windows: the core offers none of the kit's windows")
		return
	if "WindowRequest" not in names or "WindowRequestBuffer" not in names:
		sys.exit("add-windows: core.wbx has the exports of %s but does not answer for windows: define "
			"WBX_WINDOWS_IMPLEMENTATION before including waterbox_windows.h in one of its files" % ", ".join(w[0] for w in chosen))
	# the QML
	out = os.path.join(staging, "windows", "kit")
	os.makedirs(out, exist_ok=True)
	for w in chosen:
		shutil.copyfile(os.path.join(HERE, "qml", w[1]), os.path.join(out, w[1]))
	# the texts, into each table the package has (English's for one the kit lacks)
	kit = {}
	for f in os.listdir(os.path.join(HERE, "languages")):
		if f.endswith(".json"):
			kit[f[:-5]] = json.load(open(os.path.join(HERE, "languages", f), encoding="utf-8"))["texts"]
	tables = os.path.join(staging, "languages")
	for f in sorted(os.listdir(tables)) if os.path.isdir(tables) else []:
		if not f.endswith(".json"):
			continue
		path = os.path.join(tables, f)
		table = json.load(open(path, encoding="utf-8"))
		texts = table.setdefault("texts", {})
		for k, v in kit.get(f[:-5], kit["en"]).items():
			texts.setdefault(k, v)
		open(path, "w", encoding="utf-8").write(json.dumps(table, indent="\t", ensure_ascii=False) + "\n")
	# the declarations, after the core's own windows
	config_path = os.path.join(staging, "waterbox.config")
	config = json.load(open(config_path, encoding="utf-8"))
	windows = config.setdefault("windows", [])
	have = {w.get("id") for w in windows}
	for w in chosen:
		if w[0] not in have:
			windows.append({"id": w[0], "menu": w[2], "qml": "windows/kit/" + w[1]})
	open(config_path, "w", encoding="utf-8").write(json.dumps(config, indent=2, ensure_ascii=False) + "\n")
	print("add-windows: " + ", ".join(w[0] for w in chosen))


if __name__ == "__main__":
	main()
