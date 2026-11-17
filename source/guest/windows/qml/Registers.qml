import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

/* CPU Registers, the miniBox kit's (waterbox_windows.h, kit.registers): the
 * registers and flags as the machine has them after each frame, and while the
 * core holds a frame; a value typed (hexadecimal) is set, where the core lets. */
Item {
	implicitWidth: 300
	implicitHeight: 360

	ColumnLayout {
		anchors.fill: parent
		anchors.margins: 10
		spacing: 6

		ListView {
			objectName: "registers"
			Layout.fillWidth: true
			Layout.fillHeight: true
			clip: true
			spacing: 2
			model: core.rows("registers")
			delegate: RowLayout {
				required property string name
				required property string value
				width: ListView.view.width
				spacing: 8
				Label { text: name; font.family: "monospace"; Layout.preferredWidth: 80 }
				TextField {
					objectName: "value_" + name
					text: value
					readOnly: !core.settable
					font.family: "monospace"
					Layout.fillWidth: true
					onEditingFinished: if (core.settable && text !== value) core.run("set", [name, text])
				}
			}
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
