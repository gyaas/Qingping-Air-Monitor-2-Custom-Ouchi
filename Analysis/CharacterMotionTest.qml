import QtQuick 2.12
// Standalone character motion test. Does not touch the home screen.
// The character bobs and walks left/right in timer steps.
Rectangle {
    width: 720
    height: 720
    color: "#101216"
    property int step: 0
    property int dir: 1
    Image {
        id: chara
        source: "themes/muse/muse.png"
        width: 240
        height: 240
        x: 240
        y: 300
    }
    Text {
        anchors.horizontalCenter: parent.horizontalCenter
        y: 80
        text: "character motion test"
        color: "#ffffff"
        font.pixelSize: 32
    }
    Timer {
        interval: 160
        running: true
        repeat: true
        onTriggered: {
            parent.step += 1
            chara.y = 300 + ((parent.step % 2) ? -8 : 0)
            chara.x += 6 * parent.dir
            if (chara.x > 440) parent.dir = -1
            if (chara.x < 40) parent.dir = 1
        }
    }
}
