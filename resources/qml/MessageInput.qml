// SPDX-FileCopyrightText: Nheko Contributors
//
// SPDX-License-Identifier: GPL-3.0-or-later

import "./emoji"
import "./voip"
import "./ui"
import QtMultimedia
import QtQuick 2.12
import QtQuick.Controls 2.3
import QtQuick.Layouts 1.2
import QtQuick.Window 2.13
import im.nheko 1.0

Rectangle {
    id: inputBar

    property bool showAllButtons: width > 450 || (messageInput.length == 0 && !messageInput.inputMethodComposing)
    readonly property string text: messageInput.text
    readonly property bool recordingActive: VoiceRecorder.recording || VoiceRecorder.hasRecording
    // recording errors must never block the composer: they are shown as a
    // small banner above the text input and auto-dismiss after a few seconds
    readonly property bool errorVisible: VoiceRecorder.error !== "" && !inputBar.recordingActive

    function formatTime(ms) {
        const total = Math.max(0, Math.floor(ms / 1000));
        return Math.floor(total / 60) + ":" + String(total % 60).padStart(2, "0");
    }

    Layout.fillWidth: true
    Layout.minimumHeight: 40
    Layout.preferredHeight: (recordingActive ? Math.max(40, recordingRow.implicitHeight + 16) : row.implicitHeight) + (errorVisible ? errorRow.height + 12 : 0)
    color: palette.window

    Component {
        id: placeCallDialog

        PlaceCall {
        }
    }
    Component {
        id: screenShareDialog

        ScreenShare {
        }
    }
    RowLayout {
        id: row

        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.top: parent.top
        anchors.topMargin: inputBar.errorVisible ? errorRow.height + 12 : 0
        spacing: 0
        visible: !inputBar.recordingActive && (room ? room.permissions.canSend(MtxEvent.TextMessage) : false)

        ImageButton {
            Layout.alignment: Qt.AlignBottom
            Layout.margins: 8
            ToolTip.text: CallManager.isOnCall ? qsTr("Hang up") : (CallManager.isOnCallOnOtherDevice ? qsTr("Already on a call") : qsTr("Place a call"))
            ToolTip.visible: hovered
            Layout.preferredHeight: 22
            hoverEnabled: true
            image: CallManager.isOnCall ? ":/icons/icons/ui/end-call.svg" : ":/icons/icons/ui/place-call.svg"
            opacity: (CallManager.haveCallInvite || CallManager.isOnCallOnOtherDevice) ? 0.3 : 1
            visible: CallManager.callsSupported && showAllButtons
            Layout.preferredWidth: 22

            onClicked: {
                if (room) {
                    if (CallManager.haveCallInvite) {
                        return;
                    } else if (CallManager.isOnCall) {
                        CallManager.hangUp();
                    } else if (CallManager.isOnCallOnOtherDevice) {
                        return;
                    } else {
                        var dialog = placeCallDialog.createObject(timelineRoot);
                        dialog.open();
                        timelineRoot.destroyOnClose(dialog);
                    }
                }
            }
        }
        ImageButton {
            Layout.alignment: Qt.AlignBottom
            Layout.margins: 8
            ToolTip.text: qsTr("Send a file")
            ToolTip.visible: hovered
            Layout.preferredHeight: 22
            hoverEnabled: true
            image: ":/icons/icons/ui/attach.svg"
            visible: showAllButtons
            Layout.preferredWidth: 22

            onClicked: room.input.openFileSelection()

            Rectangle {
                anchors.fill: parent
                color: palette.window
                visible: room && room.input.uploading

                Spinner {
                    anchors.centerIn: parent
                    height: parent.height / 2
                    running: parent.visible
                }
            }
        }
        ScrollView {
            id: textInput

            Layout.alignment: Qt.AlignVCenter
            Layout.fillWidth: true
            Layout.maximumHeight: Window.height / 4
            Layout.minimumHeight: fontMetrics.lineSpacing
            Layout.preferredHeight: contentHeight
            ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
            contentWidth: availableWidth

            TextArea {
                id: messageInput

                property int completerTriggeredAt: 0
                property string lastChar

                function insertCompletion(completion) {
                    messageInput.remove(completerTriggeredAt, cursorPosition);
                    messageInput.insert(cursorPosition, completion);
                    let userid = completer.currentUserid();
                    if (userid) {
                        room.input.addMention(userid, completion);
                    }
                }
                function openCompleter(pos, type) {
                    if (popup.opened)
                        return;
                    completerTriggeredAt = pos;
                    completer.completerName = type;
                    popup.open();
                    completer.completer.setSearchString(messageInput.getText(completerTriggeredAt, cursorPosition) + messageInput.preeditText);
                }
                function positionCursorAtEnd() {
                    cursorPosition = messageInput.length;
                }
                function positionCursorAtStart() {
                    cursorPosition = 0;
                }

                background: null
                bottomPadding: 8
                color: palette.text
                focus: true
                leftPadding: inputBar.showAllButtons ? 0 : 8
                padding: 0
                placeholderText: qsTr("Write a message...")
                placeholderTextColor: palette.buttonText
                selectByMouse: true
                topPadding: 8
                verticalAlignment: TextEdit.AlignVCenter
                width: textInput.width
                wrapMode: TextEdit.Wrap

                Keys.onPressed: event => {
                    if (event.matches(StandardKey.Paste)) {
                        event.accepted = room.input.tryPasteAttachment(false);
                    } else if (event.key == Qt.Key_Space) {
                        // close popup if user enters space after colon
                        if (cursorPosition == completerTriggeredAt + 1)
                            popup.close();
                        if (popup.opened && completer.count <= 0)
                            popup.close();
                    } else if (event.modifiers == Qt.ControlModifier && event.key == Qt.Key_U) {
                        messageInput.clear();
                    } else if (event.modifiers == Qt.ControlModifier && event.key == Qt.Key_P) {
                        messageInput.text = room.input.previousText();
                    } else if (event.modifiers == Qt.ControlModifier && event.key == Qt.Key_N) {
                        messageInput.text = room.input.nextText();
                    } else if (event.key == Qt.Key_Escape && popup.opened) {
                        completer.completerName = "";
                        popup.close();
                        event.accepted = true;
                    } else if (event.matches(StandardKey.SelectAll) && popup.opened) {
                        completer.completerName = "";
                        popup.close();
                    } else if (event.matches(StandardKey.InsertLineSeparator)) {
                        if (popup.opened)
                            popup.close();
                        if (Settings.invertEnterKey) {
                            room.input.send();
                            event.accepted = true;
                        }
                    } else if (event.matches(StandardKey.InsertParagraphSeparator)) {
                        if (popup.opened) {
                            var currentCompletion = completer.currentCompletion();
                            let userid = completer.currentUserid();

                            completer.completerName = "";
                            popup.close();

                            if (currentCompletion) {
                                messageInput.insertCompletion(currentCompletion);
                                if (userid) {
                                    console.log(userid);
                                    room.input.addMention(userid, currentCompletion);
                                }
                                event.accepted = true;
                                return;
                            }
                        }
                        if (!Settings.invertEnterKey) {
                            room.input.send();
                            event.accepted = true;
                        }
                    } else if (event.key == Qt.Key_Tab && (event.modifiers == Qt.NoModifier || event.modifiers == Qt.ShiftModifier)) {
                        event.accepted = true;
                        if (popup.opened) {
                            if (event.modifiers & Qt.ShiftModifier)
                                completer.down();
                            else
                                completer.up();
                        } else {
                            var pos = cursorPosition - 1;
                            while (pos > -1) {
                                var t = messageInput.getText(pos, pos + 1);
                                console.log('"' + t + '"');
                                if (t == '@') {
                                    messageInput.openCompleter(pos, "user");
                                    return;
                                } else if (t == ' ' || t == '\t') {
                                    messageInput.openCompleter(pos + 1, "user");
                                    return;
                                } else if (t == ':') {
                                    messageInput.openCompleter(pos, "emoji");
                                    return;
                                } else if (t == '~') {
                                    messageInput.openCompleter(pos, "customEmoji");
                                    return;
                                }
                                pos = pos - 1;
                            }
                            // At start of input
                            messageInput.openCompleter(0, "user");
                        }
                    } else if (event.key == Qt.Key_Up && popup.opened) {
                        event.accepted = true;
                        completer.up();
                    } else if ((event.key == Qt.Key_Down || event.key == Qt.Key_Backtab) && popup.opened) {
                        event.accepted = true;
                        completer.down();
                    } else if (event.key == Qt.Key_Up && (event.modifiers == Qt.NoModifier || event.modifiers == Qt.KeypadModifier)) {
                        if (cursorPosition == 0) {
                            event.accepted = true;
                            var idx = room.edit ? room.idToIndex(room.edit) + 1 : 0;
                            while (true) {
                                var id = room.indexToId(idx);
                                if (!id || room.getDump(id, "").isEditable) {
                                    room.edit = id;
                                    cursorPosition = 0;
                                    Qt.callLater(positionCursorAtEnd);
                                    break;
                                }
                                idx++;
                            }
                        } else if (positionAt(0, cursorRectangle.y + cursorRectangle.height / 2) === 0) {
                            event.accepted = true;
                            positionCursorAtStart();
                        }
                    } else if (event.key == Qt.Key_Down && (event.modifiers == Qt.NoModifier || event.modifiers == Qt.KeypadModifier)) {
                        if (cursorPosition == messageInput.length && room.edit) {
                            event.accepted = true;
                            var idx = room.idToIndex(room.edit) - 1;
                            while (true) {
                                var id = room.indexToId(idx);
                                if (!id || room.getDump(id, "").isEditable) {
                                    room.edit = id;
                                    Qt.callLater(positionCursorAtStart);
                                    break;
                                }
                                idx--;
                            }
                        } else if (positionAt(width, cursorRectangle.y + cursorRectangle.height / 2) === messageInput.length) {
                            event.accepted = true;
                            positionCursorAtEnd();
                        }
                    }
                }
                // Ensure that we get escape key press events first.
                Keys.onShortcutOverride: event => event.accepted = (popup.opened && (event.key === Qt.Key_Escape || event.key === Qt.Key_Tab || event.key === Qt.Key_Enter || event.key === Qt.Key_Space))
                onCursorPositionChanged: {
                    if (!room)
                        return;
                    room.input.updateState(selectionStart, selectionEnd, cursorPosition, text);
                    if (popup.opened && cursorPosition <= completerTriggeredAt)
                        popup.close();
                    if (popup.opened)
                        completer.completer.setSearchString(messageInput.getText(completerTriggeredAt, cursorPosition) + messageInput.preeditText);
                }
                onPreeditTextChanged: {
                    if (popup.opened)
                        completer.completer.setSearchString(messageInput.getText(completerTriggeredAt, cursorPosition) + messageInput.preeditText);
                }
                onSelectionEndChanged: room.input.updateState(selectionStart, selectionEnd, cursorPosition, text)
                onSelectionStartChanged: room.input.updateState(selectionStart, selectionEnd, cursorPosition, text)
                onTextChanged: {
                    if (room)
                        room.input.updateState(selectionStart, selectionEnd, cursorPosition, text);
                    forceActiveFocus();
                    if (cursorPosition > 0)
                        lastChar = text.charAt(cursorPosition - 1);
                    else
                        lastChar = '';
                    if (lastChar == '@') {
                        messageInput.openCompleter(selectionStart - 1, "user");
                    } else if (lastChar == ':') {
                        messageInput.openCompleter(selectionStart - 1, "emoji");
                    } else if (lastChar == '#') {
                        messageInput.openCompleter(selectionStart - 1, "roomAliases");
                    } else if (lastChar == "/" && cursorPosition == 1) {
                        messageInput.openCompleter(selectionStart - 1, "command");
                    }
                }

                Connections {
                    function onRoomChanged() {
                        messageInput.clear();
                        if (room)
                            messageInput.append(room.input.text);
                        completer.completerName = "";
                        messageInput.forceActiveFocus();
                        // don't carry recordings across rooms
                        previewPlayer.stop();
                        if (VoiceRecorder.recording)
                            VoiceRecorder.cancelRecording();
                        else if (VoiceRecorder.hasRecording)
                            VoiceRecorder.discardPreview();
                    }

                    target: timelineView
                }
                Connections {
                    function onCompletionClicked(completion) {
                        messageInput.insertCompletion(completion);
                    }

                    target: completer
                }
                Popup {
                    id: popup

                    background: null
                    padding: 0
                    x: messageInput.positionToRectangle(messageInput.completerTriggeredAt).x
                    y: messageInput.positionToRectangle(messageInput.completerTriggeredAt).y - height

                    enter: Transition {
                        NumberAnimation {
                            duration: 100
                            from: 0
                            property: "opacity"
                            to: 1
                        }
                    }
                    exit: Transition {
                        NumberAnimation {
                            duration: 100
                            from: 1
                            property: "opacity"
                            to: 0
                        }
                    }

                    contentItem: Completer {
                        id: completer

                        rowMargin: 2
                        rowSpacing: 0
                    }
                }
                Connections {
                    function onTextChanged(newText) {
                        messageInput.text = newText;
                        messageInput.cursorPosition = newText.length;
                    }

                    ignoreUnknownSignals: true
                    target: room ? room.input : null
                }
                Connections {
                    function onEditChanged() {
                        messageInput.forceActiveFocus();
                    }
                    function onReplyChanged() {
                        messageInput.forceActiveFocus();
                    }
                    function onThreadChanged() {
                        messageInput.forceActiveFocus();
                    }

                    ignoreUnknownSignals: true
                    target: room
                }
                Connections {
                    function onFocusInput() {
                        messageInput.forceActiveFocus();
                    }

                    target: TimelineManager
                }
                MouseArea {
                    acceptedButtons: Qt.MiddleButton
                    // workaround for wrong cursor shape on some platforms
                    anchors.fill: parent
                    cursorShape: Qt.IBeamCursor

                    onPressed: mouse => mouse.accepted = room.input.tryPasteAttachment(true)
                }
            }
        }
        ImageButton {
            id: stickerButton

            Layout.alignment: Qt.AlignRight | Qt.AlignBottom
            Layout.margins: 8
            ToolTip.text: qsTr("Stickers")
            ToolTip.visible: hovered
            Layout.preferredHeight: 22
            hoverEnabled: true
            image: ":/icons/icons/ui/sticky-note-solid.svg"
            visible: showAllButtons
            Layout.preferredWidth: 22

            onClicked: stickerPopup.visible ? stickerPopup.close() : stickerPopup.show(stickerButton, room.roomId, function (row) {
                    room.input.sticker(row);
                    TimelineManager.focusMessageInput();
                })

            StickerPicker {
                id: stickerPopup

                emoji: false
            }
        }
        ImageButton {
            id: emojiButton

            Layout.alignment: Qt.AlignRight | Qt.AlignBottom
            Layout.margins: 8
            ToolTip.text: qsTr("Emoji")
            ToolTip.visible: hovered
            Layout.preferredHeight: 22
            hoverEnabled: true
            image: ":/icons/icons/ui/smile.svg"
            Layout.preferredWidth: 22

            onClicked: emojiPopup.visible ? emojiPopup.close() : emojiPopup.show(emojiButton, room.roomId, function (plaintext, markdown) {
                    messageInput.insert(messageInput.cursorPosition, markdown);
                    TimelineManager.focusMessageInput();
                })

            StickerPicker {
                id: emojiPopup

                emoji: true
            }
        }
        // One click starts a hands-free recording session,
        // stop/cancel/send live in the recording bar that replaces the
        // composer while the recording is active
        ImageButton {
            id: micButton

            Layout.alignment: Qt.AlignRight | Qt.AlignBottom
            Layout.margins: 8
            ToolTip.text: qsTr("Record a voice message")
            ToolTip.visible: hovered
            Layout.preferredHeight: 22
            hoverEnabled: true
            image: ":/icons/icons/ui/microphone-unmute.svg"
            Layout.preferredWidth: 22

            onClicked: {
                if (!VoiceRecorder.recording && !VoiceRecorder.hasRecording)
                    VoiceRecorder.startRecording();
            }
        }
        ImageButton {
            Layout.alignment: Qt.AlignRight | Qt.AlignBottom
            Layout.margins: 8
            Layout.rightMargin: 8
            ToolTip.text: qsTr("Send")
            ToolTip.visible: hovered
            Layout.preferredHeight: 22
            hoverEnabled: true
            image: ":/icons/icons/ui/send.svg"
            Layout.preferredWidth: 22

            onClicked: {
                room.input.send();
            }
        }
    }
    RowLayout {
        id: recordingRow

        anchors.fill: parent
        anchors.margins: 8
        spacing: 8
        focus: inputBar.recordingActive === true
        // the === true guards make sure this bar can never show up because of
        // a broken binding: QML resets a property to its default (true for
        // visible) when its binding evaluates to undefined
        visible: inputBar.recordingActive === true

        Keys.onEscapePressed: {
            if (VoiceRecorder.recording)
                VoiceRecorder.cancelRecording();
            else if (VoiceRecorder.hasRecording)
                VoiceRecorder.discardPreview();
            previewPlayer.stop();
        }

        // live recording display
        RowLayout {
            spacing: 8
            Layout.fillWidth: true
            visible: VoiceRecorder.recording === true

            Rectangle {
                Layout.preferredWidth: 10
                Layout.preferredHeight: 10
                color: "#e53935"
                radius: 5

                SequentialAnimation on opacity {
                    running: VoiceRecorder.recording
                    loops: Animation.Infinite

                    NumberAnimation {
                        duration: 700
                        from: 1
                        to: 0.2
                    }
                    NumberAnimation {
                        duration: 700
                        from: 0.2
                        to: 1
                    }
                }
            }
            Label {
                color: palette.text
                text: inputBar.formatTime(VoiceRecorder.elapsedMs)
            }
            // the live waveform absorbs the remaining width, so the buttons
            // to the right always stay on screen, even on narrow phones
            Item {
                id: liveWaveSlot

                Layout.fillWidth: true
                Layout.minimumWidth: 24
                Layout.rightMargin: 8
                Layout.preferredHeight: 24

                Row {
                    id: liveWave

                    anchors.verticalCenter: parent.verticalCenter
                    spacing: 2

                    // 3px bar + 2px gap
                    readonly property int maxBars: Math.max(4, Math.floor((liveWaveSlot.width + spacing) / 5))

                    Repeater {
                        model: Math.min(inputBar.width > 350 ? 40 : 20, liveWave.maxBars)

                        Rectangle {
                            required property int index

                            color: palette.highlight
                            radius: 1.5
                            width: 3
                            height: 2 + Math.round((index < VoiceRecorder.liveLevels.length ? VoiceRecorder.liveLevels[index] : 0) * 22)
                            y: (liveWave.height - height) / 2
                        }
                    }
                }
            }
        }

        // preview before sending
        RowLayout {
            spacing: 8
            Layout.fillWidth: true
            visible: VoiceRecorder.hasRecording === true

            ImageButton {
                ToolTip.text: previewPlayer.playbackState === MediaPlayer.PlayingState ? qsTr("Stop playback") : qsTr("Play recording")
                ToolTip.visible: hovered
                Layout.preferredHeight: 22
                Layout.preferredWidth: 22
                hoverEnabled: true
                image: previewPlayer.playbackState === MediaPlayer.PlayingState ? ":/icons/icons/ui/pause-symbol.svg" : ":/icons/icons/ui/play-sign.svg"

                onClicked: {
                    if (previewPlayer.playbackState === MediaPlayer.PlayingState)
                        previewPlayer.stop();
                    else
                        previewPlayer.play();
                }
            }
            // the preview waveform absorbs the remaining width and shows a
            // downsampled selection of the recorded points, so even long
            // recordings never push the discard/send buttons off screen
            Item {
                id: previewWaveSlot

                Layout.fillWidth: true
                Layout.minimumWidth: 24
                Layout.rightMargin: 8
                Layout.preferredHeight: 24

                Row {
                    id: previewWave

                    anchors.verticalCenter: parent.verticalCenter
                    spacing: 2

                    readonly property int maxBars: Math.max(4, Math.floor((previewWaveSlot.width + spacing) / 6))
                    readonly property int total: VoiceRecorder.recordedWaveform.length
                    readonly property int shown: Math.min(total, maxBars)

                    Repeater {
                        model: previewWave.shown

                        Rectangle {
                            required property int index

                            // map the displayed bar to a source point, evenly
                            // spread over the whole recording
                            readonly property int srcIndex: previewWave.total > 0 ? Math.min(previewWave.total - 1, Math.floor(index * previewWave.total / previewWave.shown)) : 0
                            readonly property real playedRatio: previewPlayer.duration > 0 ? previewPlayer.position / previewPlayer.duration : 0
                            readonly property bool played: (index + 1) / previewWave.shown <= playedRatio

                            width: 4
                            radius: 2
                            height: 2 + Math.round((VoiceRecorder.recordedWaveform[srcIndex] / 1024.0) * 22)
                            y: (previewWave.height - height) / 2
                            color: played ? palette.highlight : palette.buttonText
                        }
                    }
                }
            }
            Label {
                color: palette.text
                text: inputBar.formatTime(VoiceRecorder.recordedDurationMs)
            }
        }
        // a silent recording looks exactly like a broken recorder on the
        // phone, so say what actually happened: the microphone delivered
        // no audible audio at all (muted mic, wrong system sound routing)
        Label {
            Layout.fillWidth: true
            visible: VoiceRecorder.recordingSilent === true
            color: "#e53935"
            font.pixelSize: 12
            wrapMode: Text.Wrap
            text: qsTr("The recording is silent: the system delivered no audible audio from the microphone. Check that it is not muted or turned all the way down, and that the sound settings route it to this app.")
        }
        // technical details behind the silence verdict (engine, input
        // device, measured levels), so a broken sound setup can be
        // diagnosed from a single screenshot
        Label {
            Layout.fillWidth: true
            visible: VoiceRecorder.recordingSilent === true && VoiceRecorder.recordingDiagnostics !== ""
            color: palette.placeholderText
            font.pixelSize: 11
            wrapMode: Text.Wrap
            text: VoiceRecorder.recordingDiagnostics
        }

        ImageButton {
            ToolTip.text: VoiceRecorder.recording ? qsTr("Cancel recording") : qsTr("Discard recording")
            ToolTip.visible: hovered
            Layout.preferredHeight: 22
            hoverEnabled: true
            image: ":/icons/icons/ui/delete.svg"
            Layout.preferredWidth: 22

            onClicked: {
                previewPlayer.stop();
                if (VoiceRecorder.recording)
                    VoiceRecorder.cancelRecording();
                else if (VoiceRecorder.hasRecording)
                    VoiceRecorder.discardPreview();
            }
        }

        // stop button while recording
        AbstractButton {
            id: stopButton

            Layout.preferredHeight: 22
            Layout.preferredWidth: 22
            hoverEnabled: true
            visible: VoiceRecorder.recording === true

            background: Rectangle {
                anchors.fill: parent
                color: "transparent"
            }
            contentItem: Item {
                Rectangle {
                    anchors.centerIn: parent
                    width: 12
                    height: 12
                    radius: 2
                    color: "#e53935"
                }
            }

            onClicked: {
                VoiceRecorder.stopRecording();
            }
        }

        // send button in preview state
        ImageButton {
            Layout.alignment: Qt.AlignRight
            ToolTip.text: qsTr("Send voice message")
            ToolTip.visible: hovered
            Layout.preferredHeight: 22
            hoverEnabled: true
            image: ":/icons/icons/ui/send.svg"
            Layout.preferredWidth: 22
            visible: VoiceRecorder.hasRecording === true

            onClicked: {
                previewPlayer.stop();
                room.input.sendVoiceMessage(VoiceRecorder.recordedFile,
                                            VoiceRecorder.recordedDurationMs,
                                            VoiceRecorder.recordedWaveform);
                VoiceRecorder.discardPreview();
            }
        }
    }

    // recording failures are surfaced here instead of being swallowed,
    // otherwise the mic button would simply appear to do nothing.
    // This sits above the composer and never replaces it.
    RowLayout {
        id: errorRow

        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.topMargin: 4
        anchors.leftMargin: 8
        anchors.rightMargin: 8
        spacing: 8
        height: implicitHeight
        visible: inputBar.errorVisible === true

        Label {
            Layout.fillWidth: true
            color: "#e53935"
            elide: Text.ElideRight
            maximumLineCount: 2
            wrapMode: Text.Wrap
            text: VoiceRecorder.error
        }
        ImageButton {
            ToolTip.text: qsTr("Dismiss")
            ToolTip.visible: hovered
            Layout.preferredHeight: 22
            Layout.preferredWidth: 22
            hoverEnabled: true
            image: ":/icons/icons/ui/dismiss.svg"

            onClicked: VoiceRecorder.clearError()
        }
    }
    Timer {
        interval: 8000
        running: VoiceRecorder.error !== "" && !inputBar.recordingActive
        onTriggered: VoiceRecorder.clearError()
    }
    MediaPlayer {
        id: previewPlayer

        audioOutput: AudioOutput {
            volume: 0.9
        }
        source: VoiceRecorder.recordedFile
    }
    Label {
        anchors.centerIn: parent
        color: palette.placeholderText
        text: qsTr("You don't have permission to send messages in this room")
        visible: room ? (!room.permissions.canSend(MtxEvent.TextMessage)) : false
    }
}
