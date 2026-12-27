import QtQuick 2.12

// HH:MM:SS clock, all digits the same size. No animation.
// Each character sits in a fixed-width cell, so the clock does not
// jitter sideways when the seconds change, even with a proportional font.
// Total width is about pixelSize * 4.48 (e.g. 140 -> about 627 px,
// which fits the 720 px wide CGS2 screen with margin).
Item {
    id: root

    property int pixelSize: 140
    property color color: "white"
    property string timeText: "00:00:00"

    width: row.width
    height: pixelSize * 1.2

    function pad2(n) {
        return (n < 10 ? "0" : "") + n;
    }

    function updateTime() {
        var now = new Date();
        timeText = pad2(now.getHours()) + ":"
                 + pad2(now.getMinutes()) + ":"
                 + pad2(now.getSeconds());
        // Wake up just after the next second boundary instead of
        // polling: one timer tick per second, no drift build-up.
        timer.interval = 1005 - (now.getTime() % 1000);
    }

    Component.onCompleted: updateTime()

    Timer {
        id: timer
        interval: 1000
        running: true
        repeat: true
        onTriggered: root.updateTime()
    }

    Row {
        id: row
        anchors.centerIn: parent
        spacing: 0

        Repeater {
            model: 8
            Text {
                text: root.timeText.charAt(index)
                color: root.color
                font.pixelSize: root.pixelSize
                width: (index === 2 || index === 5)
                       ? root.pixelSize * 0.38
                       : root.pixelSize * 0.62
                horizontalAlignment: Text.AlignHCenter
            }
        }
    }
}
