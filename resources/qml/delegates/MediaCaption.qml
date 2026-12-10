// SPDX-FileCopyrightText: Nheko Contributors
//
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import im.nheko

// Caption of an image, video, audio or file message, see MSC2530
TextMessage {
    // keeps narrow media from squeezing the caption into a column of single words
    readonly property real minimumWidth: Math.min(implicitWidth, fontMetrics.averageCharacterWidth * 30)

    isOnlyEmoji: false
    keepFullText: true
}
