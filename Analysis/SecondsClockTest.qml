import QtQuick 2.12

// Standalone check screen for the CGS2 (720x720): only the HH:MM:SS
// clock, nothing else. This is for verifying on the real device that
// qmlscene can take the display and that seconds tick once per second.
// Do not run it while the stock app owns the display; how to hand the
// display over safely is decided after the read-only device survey.
Rectangle {
    width: 720
    height: 720
    color: "black"

    ClockHHMMSS {
        anchors.centerIn: parent
        pixelSize: 140
        color: "white"
    }
}
