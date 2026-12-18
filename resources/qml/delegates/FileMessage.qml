// SPDX-FileCopyrightText: Nheko Contributors
//
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Layouts
import QtQuick.Controls
import im.nheko

Item {
    id: evRoot

    required property string eventId
    required property string body
    required property string formattedBody
    required property bool hasCaption
    required property string filename
    required property string filesize

    property int metadataWidth: 0
    property bool fitsMetadata: false

    property string copyText: hasCaption ? caption.copyText : ""
    property string hoveredLink: hasCaption ? caption.hoveredLink : ""

    implicitWidth: hasCaption ? Math.max(filePill.implicitWidth, caption.minimumWidth) : filePill.implicitWidth
    implicitHeight: filePill.height + (hasCaption ? Nheko.paddingSmall + caption.height : 0)

    Control {
        id: filePill

        width: Math.min(parent.width, implicitWidth)
        padding: Settings.bubbles? 8 : 12
        //Layout.preferredHeight: rowa.implicitHeight + padding
        //Layout.maximumWidth: rowa.Layout.maximumWidth + metadataWidth + padding

        Layout.maximumWidth: rowa.Layout.maximumWidth + padding * 2

        contentItem: RowLayout {
            id: rowa

            spacing: 16

            Rectangle {
                id: button

                color: palette.light
                radius: 22
                Layout.preferredHeight: 44
                Layout.preferredWidth: 44

                Image {
                    id: img

                    height: 40
                    width: 40
                    sourceSize.height: 40
                    sourceSize.width: 40

                    anchors.centerIn: parent
                    source: "qrc:/icons/icons/ui/download.svg"
                    fillMode: Image.Pad
                }

                TapHandler {
                    onSingleTapped: room.saveMedia(eventId)
                    gesturePolicy: TapHandler.ReleaseWithinBounds
                }

                NhekoCursorShape {
                    anchors.fill: parent
                    cursorShape: Qt.PointingHandCursor
                }

            }

            ColumnLayout {
                id: col

                Text {
                    id: filename_

                    Layout.fillWidth: true
                    Layout.maximumWidth: implicitWidth + 1
                    text: evRoot.filename
                    textFormat: Text.PlainText
                    elide: Text.ElideRight
                    color: palette.text
                }

                Text {
                    id: filesize_

                    Layout.fillWidth: true
                    Layout.maximumWidth: implicitWidth + 1
                    text: evRoot.filesize
                    textFormat: Text.PlainText
                    elide: Text.ElideRight
                    color: palette.text
                }

            }

        }

        background: Rectangle {
            color: palette.alternateBase
            radius: fontMetrics.lineSpacing / 2 + 2 * Nheko.paddingSmall
            visible: !Settings.bubbles // the bubble in a bubble looks odd
        }

    }

    MediaCaption {
        id: caption

        anchors.top: filePill.bottom
        anchors.topMargin: Nheko.paddingSmall
        width: parent.width
        visible: evRoot.hasCaption

        body: evRoot.hasCaption ? evRoot.body : ""
        formatted: evRoot.hasCaption ? evRoot.formattedBody : ""
        isReply: evRoot.EventDelegateChooser.isReply
    }

}
