import QtQuick
import QtQuick.Window
import org.kde.plasma.plasmoid
import "org/anispaper/frame" as AnisPaperFrame

WallpaperItem {
    id: root

    AnisPaperFrame.FrameBridgeSupport { id: bridgeSupport }

    readonly property string frameOutput: {
        const configured = String(root.configuration.Output || "").trim()
        const current = String(Screen.name || "").trim()
        // Configuration written by a different display backend can name a
        // connector that no longer exists (for example HDMI-A-1 on Wayland
        // versus HDMI-A-0 on X11). Each WallpaperItem belongs to one screen;
        // use its live connector when the stored value is stale.
        return current.length > 0 && configured !== current ? current
             : configured.length > 0 ? configured : current
    }
    AnisPaperFrame.AnisPaperView {
        anchors.fill: parent
        output: root.frameOutput
    }
}
