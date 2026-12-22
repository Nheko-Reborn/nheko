// SPDX-FileCopyrightText: Nheko Contributors
//
// SPDX-License-Identifier: GPL-3.0-or-later

import QtMultimedia
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import im.nheko

Item {
    id: voiceBubble

    required property int duration
    required property string eventId
    required property string url
    required property string body
    required property string filesize
    required property var waveform

    readonly property bool playing: media.playbackState === MediaPlayer.PlayingState
    readonly property bool loading: pendingPlay && !media.loaded
    readonly property int shownDuration: media.duration > 0 ? media.duration : duration
    readonly property double progress: media.duration > 0 ? Math.min(1, media.position / media.duration) : 0
    // true while the user asked for playback but the media is still being fetched
    property bool pendingPlay: false

    // Estimated width of the timestamp overlay the message style draws in the
    // bottom right corner. Whenever the timeline is too narrow to fit our
    // content plus that overlay next to each other, the content row keeps
    // this much space free on the right, so the waveform never paints over
    // the duration or the timestamp. When there is room, the bubble is sized
    // to its content instead, so the message style can place the overlay
    // beside it (TimelineBubbleMessageStyle widens the bubble by
    // metadata.width in that case).
    readonly property int metadataGap: 90
    readonly property int contentWidth: playButton.width + row.spacing + 220 + row.spacing + durationLabel.implicitWidth
    readonly property bool tight: parent ? (parent.width < contentWidth + metadataGap) : false

    // content-sized bubble, capped by the available timeline width; never
    // wider than the content so the layout stays stable
    implicitWidth: Math.min(parent?.width ?? contentWidth, contentWidth)
    width: implicitWidth
    implicitHeight: 34
    height: implicitHeight
    // qmllint disable required

    function formatTime(ms) {
        const total = Math.max(0, Math.floor(ms / 1000));
        return Math.floor(total / 60) + ":" + String(total % 60).padStart(2, "0");
    }

    function restartIfEnded() {
        if (media.duration > 0 && media.position >= media.duration)
            media.position = 0;
    }

    function togglePlayback() {
        // The media is usually not fetched yet, so the first tap starts the
        // download and playback starts as soon as the data is available.
        if (!media.loaded) {
            if (!pendingPlay) {
                pendingPlay = true;
                media.startDownload(false);
            }
            return;
        }

        if (playing) {
            media.pause();
        } else {
            // restart from the beginning when the end was reached
            restartIfEnded();
            media.play();
        }
    }

    Component.onCompleted: media.startDownload(true)

    MxcMedia {
        id: media

        eventId: voiceBubble.eventId
        roomm: room
    }

    Connections {
        target: media

        function onLoadedChanged() {
            if (pendingPlay && media.loaded) {
                pendingPlay = false;
                restartIfEnded();
                media.play();
            }
        }

        function onErrorOccurred(error, errorString) {
            pendingPlay = false;
            console.warn("voice message playback failed:", errorString);
        }
    }

    RowLayout {
        anchors.fill: parent
        spacing: 8

        ImageButton {
            ToolTip.text: voiceBubble.playing ? qsTr("Pause voice message") : qsTr("Play voice message")
            ToolTip.visible: hovered
            Layout.alignment: Qt.AlignVCenter
            Layout.preferredHeight: 24
            Layout.preferredWidth: 24
            hoverEnabled: true
            image: voiceBubble.loading ? ":/icons/icons/ui/refresh.svg" : (voiceBubble.playing ? ":/icons/icons/ui/pause-symbol.svg" : ":/icons/icons/ui/play-sign.svg")
            opacity: voiceBubble.loading ? 0.5 : 1.0

            // pulse while the audio is being fetched so touch input gets an
            // immediate visual response
            SequentialAnimation on opacity {
                running: voiceBubble.loading
                loops: Animation.Infinite
                NumberAnimation {
                    from: 0.5
                    to: 1.0
                    duration: 450
                }
                NumberAnimation {
                    from: 1.0
                    to: 0.5
                    duration: 450
                }
            }

            onClicked: voiceBubble.togglePlayback()
        }

        // the bars are downsampled to the width this slot actually gets, so
        // the waveform never overflows into the duration label or the
        // timestamp, no matter how many points the sender used
        Item {
            id: barsSlot

            Layout.fillWidth: true
            Layout.minimumWidth: 24
            Layout.preferredWidth: 220
            Layout.preferredHeight: 24

            Row {
                id: bars

                anchors.verticalCenter: parent.verticalCenter
                spacing: 2

                // 4px bar + 2px gap
                readonly property int srcCount: voiceBubble.waveform && voiceBubble.waveform.length > 0 ? voiceBubble.waveform.length : 1
                readonly property int shown: Math.min(srcCount, Math.max(1, Math.floor((barsSlot.width + spacing) / 6)))

                Repeater {
                    model: bars.shown

                    Rectangle {
                        required property int index

                        // map the displayed bar to a source point, evenly
                        // spread over the whole waveform
                        readonly property real amplitude: voiceBubble.waveform && voiceBubble.waveform.length > 0 ? (voiceBubble.waveform[Math.min(bars.srcCount - 1, Math.floor(index * bars.srcCount / bars.shown))] / 1024.0) : 0.3
                        readonly property bool played: ((index + 1) / bars.shown) <= voiceBubble.progress

                        color: played ? palette.highlight : palette.buttonText
                        height: 3 + Math.round(amplitude * 22)
                        opacity: played ? 1.0 : 0.65
                        radius: 2
                        width: 4
                        y: (bars.height - height) / 2
                    }
                }
            }
        }

        Label {
            id: durationLabel

            Layout.alignment: Qt.AlignVCenter
            // keep the timestamp overlay clear of the duration when the
            // timeline is too narrow to place both next to each other
            Layout.rightMargin: voiceBubble.tight ? voiceBubble.metadataGap : 0
            color: palette.buttonText
            text: voiceBubble.formatTime(voiceBubble.shownDuration)
        }
    }
}
