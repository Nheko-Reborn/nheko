// SPDX-FileCopyrightText: Nheko Contributors
//
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick 2.15
import QtQuick.Window 2.15

import ".."

import im.nheko 1.0

Window {
    id: imageOverlay

    required property string url
    required property string eventId
    required property Room room
    required property int originalWidth
    required property double proportionalHeight

    // Ids of the older and newer images in the timeline (row 0 is the newest).
    readonly property string previousEventId: (room && eventId) ? room.previousImageEventId(eventId) : ""
    readonly property string nextEventId: (room && eventId) ? room.nextImageEventId(eventId) : ""

    flags: Qt.FramelessWindowHint

    //visibility: Window.FullScreen
    color: Qt.rgba(0.2,0.2,0.2,0.66)
    Component.onCompleted: Nheko.setWindowRole(imageOverlay, "imageoverlay")

    // Undo the zoom/drag that broke the declarative placement of imgContainer.
    function resetView() {
        imgContainer.scale = 1.0;
        imgContainer.x = Qt.binding(function () {
            return (imgContainer.parent.width - imgContainer.width) / 2;
        });
        imgContainer.y = Qt.binding(function () {
            return (imgContainer.parent.height - imgContainer.height) / 2;
        });
    }

    function loadImageEvent(targetEventId) {
        if (!room || !targetEventId || targetEventId === eventId)
            return;

        var targetUrl = room.dataById(targetEventId, Room.Url, "");
        if (!targetUrl)
            return;

        // Keep the image and its layout in sync.
        imageOverlay.url = targetUrl;
        imageOverlay.originalWidth = room.dataById(targetEventId, Room.OriginalWidth, "") || 0;
        imageOverlay.proportionalHeight = room.dataById(targetEventId, Room.ProportionalHeight, "") || 0;
        imageOverlay.eventId = targetEventId;

        resetView();
    }

    function showPreviousImage() {
        loadImageEvent(previousEventId);
    }

    function showNextImage() {
        loadImageEvent(nextEventId);
    }

    Shortcut {
        sequences: [StandardKey.Cancel]
        // We don't want this to steal the focus from other dialogs!
        // Workaround for https://qt-project.atlassian.net/browse/QTBUG-141691
        id: s
        enabled: Nheko.focusWindow == Nheko.findWindow(s)
        onActivated: imageOverlay.close()
    }

    Shortcut {
        id: previousImageShortcut

        sequence: "Left"
        // Same focus workaround as the close shortcut above.
        enabled: imageOverlay.previousEventId !== "" && Nheko.focusWindow == Nheko.findWindow(previousImageShortcut)
        onActivated: imageOverlay.showPreviousImage()
    }

    Shortcut {
        id: nextImageShortcut

        sequence: "Right"
        enabled: imageOverlay.nextEventId !== "" && Nheko.focusWindow == Nheko.findWindow(nextImageShortcut)
        onActivated: imageOverlay.showNextImage()
    }

    Shortcut {
        sequences: [StandardKey.Copy]
        onActivated: {
            if (room) {
                room.copyMedia(eventId);
            } else {
                TimelineManager.copyImage(url);
            }
        }
    }

    Item {
        id: imgContainer

        property int imgSrcWidth: (imageOverlay.originalWidth && imageOverlay.originalWidth > 100) ? imageOverlay.originalWidth : Screen.width
        property int imgSrcHeight: imageOverlay.proportionalHeight ? imgSrcWidth * imageOverlay.proportionalHeight : Screen.height

        property double initialScale: Math.min(Window.height/imgSrcHeight, Window.width/imgSrcWidth, 1.0)

        height: imgSrcHeight * initialScale
        width: imgSrcWidth * initialScale

        x: (parent.width - width) / 2
        y: (parent.height - height) / 2

        Image {
            id: img

            visible: !mxcimage.loaded
            anchors.fill: parent
            source: url.replace("mxc://", "image://MxcImage/")
            asynchronous: true
            fillMode: Image.PreserveAspectFit
            smooth: true
            mipmap: true
            property bool loaded: status == Image.Ready
        }

        MxcAnimatedImage {
            id: mxcimage

            visible: loaded
            anchors.fill: parent
            roomm: imageOverlay.room
            play: !Settings.animateImagesOnHover || mouseArea.hovered
            eventId: imageOverlay.eventId
        }

        onScaleChanged: {
            if (scale > 10) scale = 10;
            if (scale < 0.1) scale = 0.1
        }
    }

    Item {
        anchors.fill: parent


        PinchHandler {
            target: imgContainer
            maximumScale: 10
            minimumScale: 0.1
        }

        WheelHandler {
            property: "scale"
            // workaround for QTBUG-87646 / QTBUG-112394 / QTBUG-112432:
            // Magic Mouse pretends to be a trackpad but doesn't work with PinchHandler
            // and we don't yet distinguish mice and trackpads on Wayland either
            acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
            target: imgContainer
        }

        DragHandler {
            target: imgContainer
        }

        HoverHandler {
            id: mouseArea
        }
    }

    // Close on a click anywhere except the buttons. It sits above the gesture
    // layer so that a drag can still take over, but below the buttons.
    MouseArea {
        anchors.fill: parent
        onClicked: imageOverlay.close()
    }

    Row {
        anchors.top: parent.top
        anchors.right: parent.right
        anchors.margins: Nheko.paddingLarge
        spacing: Nheko.paddingMedium

        ImageButton {
            height: 48
            width: 48
            hoverEnabled: true
            image: ":/icons/icons/ui/copy.svg"

            //ToolTip.visible: hovered
            //ToolTip.delay: Nheko.tooltipDelay
            //ToolTip.text: qsTr("Copy to clipboard")

            onClicked: {
                imageOverlay.hide();
                if (room) {
                    room.copyMedia(eventId);
                } else {
                    TimelineManager.copyImage(url);
                }
                imageOverlay.close();
            }
        }

        ImageButton {
            height: 48
            width: 48
            hoverEnabled: true
            image: ":/icons/icons/ui/download.svg"

            //ToolTip.visible: hovered
            //ToolTip.delay: Nheko.tooltipDelay
            //ToolTip.text: qsTr("Download")

            onClicked: {
                imageOverlay.hide();
                if (room) {
                    room.saveMedia(eventId);
                } else {
                    TimelineManager.saveMedia(url);
                }
                imageOverlay.close();
            }
        }
        ImageButton {
            height: 48
            width: 48
            hoverEnabled: true
            image: ":/icons/icons/ui/dismiss.svg"

            //ToolTip.visible: hovered
            //ToolTip.delay: Nheko.tooltipDelay
            //ToolTip.text: qsTr("Close")
            
            onClicked: imageOverlay.close()
        }
    }

    ImageButton {
        anchors.left: parent.left
        anchors.margins: Nheko.paddingLarge
        anchors.verticalCenter: parent.verticalCenter
        height: 64
        width: 64
        hoverEnabled: true
        visible: imageOverlay.previousEventId !== ""
        image: ":/icons/icons/ui/angle-arrow-left.svg"

        onClicked: imageOverlay.showPreviousImage()
    }

    ImageButton {
        anchors.right: parent.right
        anchors.margins: Nheko.paddingLarge
        anchors.verticalCenter: parent.verticalCenter
        height: 64
        width: 64
        hoverEnabled: true
        visible: imageOverlay.nextEventId !== ""
        image: ":/icons/icons/ui/angle-arrow-left.svg"
        rotation: 180

        onClicked: imageOverlay.showNextImage()
    }

}
