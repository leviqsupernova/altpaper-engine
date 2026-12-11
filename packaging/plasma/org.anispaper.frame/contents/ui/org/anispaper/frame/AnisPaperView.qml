import QtQuick
import QtQuick.Effects
import org.anispaper.frame

// One screen's wallpaper.  Which renderer it shows and where the picture goes
// come from the daemon's layout file, so dragging a position restarts nothing.
Rectangle {
    id: view

    property string output

    color: "black"
    clip: true

    LayoutWatcher {
        id: layout
        output: view.output
    }

    // Where the whole picture goes; the clip above cuts off the rest.
    function place(pictureWidth, pictureHeight) {
        layout.revision  // run the bindings again when the layout changes
        return layout.pictureRect(width, height, pictureWidth, pictureHeight)
    }

    // The picture, recoloured only while a colour option is set: the extra
    // pass costs a full-screen draw every frame.
    Item {
        anchors.fill: parent
        layer.enabled: layout.brightness !== 0 || layout.contrast !== 0 || layout.saturation !== 0
        layer.effect: MultiEffect {
            brightness: layout.brightness
            contrast: layout.contrast
            saturation: layout.saturation
        }

        // Zero-copy scene frames.  Active only while a producer hands out buffers
        // this view can import; otherwise the shared-memory Image below is shown.
        DmabufFrame {
            id: zeroCopy
            readonly property rect placed: view.place(frameWidth, frameHeight)
            x: placed.x
            y: placed.y
            width: placed.width
            height: placed.height
            output: layout.source
            z: 1
            transform: Scale { origin.x: width / 2; xScale: layout.flip ? -1 : 1 }
        }

        Image {
            readonly property rect placed: view.place(watcher.frameWidth, watcher.frameHeight)
            visible: !zeroCopy.active
            transform: Scale { origin.x: width / 2; xScale: layout.flip ? -1 : 1 }
            x: placed.x
            y: placed.y
            width: placed.width
            height: placed.height
            fillMode: Image.Stretch
            smooth: true
            mipmap: false
            cache: false
            asynchronous: false
            source: "image://anispaper/" +
                    (layout.source.length > 0 ? layout.source : "unknown") +
                    "?f=" + watcher.frameNo
            Component.onCompleted: {
                const parts = String(Qt.version).split(".")
                if (Number(parts[0]) > 6 || (Number(parts[0]) === 6 && Number(parts[1]) >= 5))
                    retainWhileLoading = true
            }
        }
    }

    FrameWatcher {
        id: watcher
        output: layout.source
    }
}
