import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Chimera

/* Surface Viewer, the miniBox kit's (waterbox_windows.h, kit.surfaces): a
 * picture the core draws for itself, chosen by its name, drawn by Chimera's
 * picture item after every frame and while the core holds a frame. */
Item {
	id: root
	implicitWidth: 520
	implicitHeight: 480
	property int zoom: 2
	readonly property var names: core.names !== "" ? JSON.parse(core.names) : []

	ColumnLayout {
		anchors.fill: parent
		anchors.margins: 8
		spacing: 6

		RowLayout {
			spacing: 8
			Label { text: texts["kit.surfaces.surface"] }
			ComboBox {
				objectName: "surface"
				model: root.names
				currentIndex: core.chosen
				onActivated: (index) => core.chosen = index
			}
			Label { text: texts["kit.surfaces.zoom"] }
			SpinBox { objectName: "zoom"; from: 1; to: 8; value: root.zoom; onValueModified: root.zoom = value }
		}
		ScrollView {
			Layout.fillWidth: true
			Layout.fillHeight: true
			clip: true
			contentWidth: picture.width
			contentHeight: picture.height
			PictureItem {
				id: picture
				objectName: "picture"
				width: core.width * root.zoom
				height: core.height * root.zoom
				source: core.picture("surface")
				fit: ({ "aspectMode": 0 })
			}
		}
	}
}
