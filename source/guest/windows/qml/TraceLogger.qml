import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

/* Trace Logger, the miniBox kit's (waterbox_windows.h, kit.trace): the core's
 * line for each instruction its CPU runs, the latest kept; Log to File... asks
 * Chimera's own dialog for a file, which the core then adds to after every
 * frame until Stop Logging to File. */
Item {
	implicitWidth: 760
	implicitHeight: 520

	ColumnLayout {
		anchors.fill: parent
		anchors.margins: 8
		spacing: 6

		RowLayout {
			Layout.fillWidth: true
			spacing: 8
			Button {
				objectName: "startStop"
				text: core.viewing ? texts["kit.trace.stop"] : texts["kit.trace.start"]
				onClicked: core.run(core.viewing ? "stop" : "start")
			}
			Button {
				objectName: "logToFile"
				text: core.logging ? texts["kit.trace.stop_file"] : texts["kit.trace.log_to_file"]
				onClicked: {
					if (core.logging) {
						files.release("log")
						core.run("stopLog")
					} else {
						files.choose("log", "log", texts["kit.trace.log_title"], [texts["kit.trace.log_filter"], texts["kit.common.all_files"]], "trace.log")
					}
				}
			}
			Button { objectName: "clear"; text: texts["kit.trace.clear"]; onClicked: core.run("clear") }
			Label { text: texts["kit.trace.keep"] }
			SpinBox {
				objectName: "keep"
				from: 1
				to: 1000000
				stepSize: 1000
				editable: true
				value: core.keep
				onValueModified: core.keep = value
			}
			Label { text: texts["kit.trace.lines"] }
			Item { Layout.fillWidth: true }
		}
		Label {
			objectName: "header"
			Layout.fillWidth: true
			text: core.header
			font.family: "monospace"
			elide: Text.ElideRight
		}
		ListView {
			id: lines
			objectName: "lines"
			Layout.fillWidth: true
			Layout.fillHeight: true
			clip: true
			model: core.rows("lines")
			delegate: Label {
				required property string line
				text: line
				font.family: "monospace"
			}
			/* the newest line in sight while it runs */
			onCountChanged: if (core.viewing) positionViewAtEnd()
			ScrollBar.vertical: ScrollBar {}
		}
		Label {
			objectName: "logFile"
			Layout.fillWidth: true
			elide: Text.ElideMiddle
			visible: core.logging
			text: texts["kit.trace.logging_to"].replace("%1", core.logFile)
		}
		Label {
			objectName: "error"
			Layout.fillWidth: true
			wrapMode: Text.Wrap
			visible: core.coreError !== ""
			text: core.coreError
			color: "#c0392b"
		}
	}
}
