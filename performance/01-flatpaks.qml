/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * First-login notice. plasma-welcome loads this from
 * extra-pages/ before Get Involved. The page is skippable.
 * It does not start the download. atropos-seed-flatpaks.timer starts
 * atropos-seed-flatpaks.service, which does.
 */

import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts

import org.kde.kirigami as Kirigami
import org.kde.plasma.welcome as Welcome
import org.kde.plasma.workspace.dbus as DBus

Welcome.Page {
    id: page

    property bool statusKnown: false
    property string activeState: ""
    property string subState: ""
    property string conditionResult: ""
    property string serviceResult: ""
    property string exitStamp: "0"
    property string conditionStamp: "0"
    property string timerCondition: ""
    property string timerConditionStamp: "0"
    property bool sawDownload: false
    property double openedAt: 0
    property double tick: 0
    property int pollId: 0

    // ConditionResult is false both before systemd has checked and when the
    // marker exists. ConditionTimestamp stays 0 until the check runs.
    // A false condition is not proof the download finished: the unit is
    // still inactive while it waits for the network, and the old page
    // stopped polling once it had said "installed".
    readonly property bool conditionChecked: Number(conditionStamp) > 0
    // The timer has the same marker condition. On a seeded system it is
    // skipped at boot and never starts the service, so the service's own
    // condition is never checked. The timer's result is the one to read.
    readonly property bool timerChecked: Number(timerConditionStamp) > 0
    readonly property bool seededAtBoot: (timerChecked && (timerCondition === "false" || timerCondition === "no"))
        || (conditionChecked && (conditionResult === "false" || conditionResult === "no"))
    // Between retries systemd reports activating/auto-restart. That is a
    // download that failed and waits for the network, not one in progress.
    readonly property bool waitingToRetry: subState === "auto-restart"
    readonly property bool serviceRunning: {
        const state = activeState
        const sub = subState
        if (sub === "auto-restart") {
            return false
        }
        return state === "activating" || state === "active" || state === "reloading" || state === "deactivating"
            || sub === "start-pre" || sub === "start" || sub === "running" || sub === "start-post"
    }
    readonly property bool serviceExited: serviceResult === "success" && Number(exitStamp) > 0
        && (activeState === "inactive" || activeState === "dead" || activeState === "failed")
    readonly property bool skippedBecauseSeeded: !sawDownload && seededAtBoot
        && (activeState === "inactive" || activeState === "dead")
        && Number(exitStamp) === 0
        && openedAt > 0 && tick - openedAt >= 20000
    readonly property string phase: {
        if (statusKnown && waitingToRetry) {
            return "waiting"
        }
        if (!statusKnown || serviceRunning) {
            return "downloading"
        }
        if (serviceExited) {
            return "ready"
        }
        if (serviceResult !== "" && serviceResult !== "success") {
            return "failed"
        }
        // The oneshot was seen running and has not exited yet.
        if (sawDownload) {
            return "downloading"
        }
        if (skippedBecauseSeeded) {
            return "ready"
        }
        return "downloading"
    }
    readonly property bool downloading: phase === "downloading"
    readonly property int bodyPx: {
        const font = Kirigami.Theme.defaultFont
        const base = font.pixelSize > 0 ? font.pixelSize : (font.pointSize > 0 ? font.pointSize * 1.33 : 14)
        return Math.round(base * 1.35)
    }

    heading: phase === "waiting"
        ? i18nc("@info:window", "Waiting for an internet connection")
        : phase === "failed"
        ? i18nc("@info:window", "Applications could not be installed")
        : downloading
            ? i18nc("@info:window", "Applications are still installing")
            : i18nc("@info:window", "Applications are installed")
    description: ""

    function unwrap(v) {
        if (v === undefined || v === null) {
            return ""
        }
        if (typeof v === "boolean") {
            return v ? "true" : "false"
        }
        if (typeof v === "number") {
            return String(v)
        }
        if (typeof v === "string") {
            return v
        }
        if (v.value !== undefined) {
            return unwrap(v.value)
        }
        if (typeof v.toString === "function") {
            const text = String(v.toString())
            if (text !== "" && text.indexOf("object") === -1) {
                return text
            }
        }
        return ""
    }

    readonly property string servicePath: "/org/freedesktop/systemd1/unit/atropos_2dseed_2dflatpaks_2eservice"
    readonly property string timerPath: "/org/freedesktop/systemd1/unit/atropos_2dseed_2dflatpaks_2etimer"

    function ask(path, iface, key, apply, id) {
        DBus.SystemBus.asyncCall({
            "service": "org.freedesktop.systemd1",
            "path": path,
            "iface": "org.freedesktop.DBus.Properties",
            "member": "Get",
            "signature": "(ss)",
            "arguments": [iface, key]
        }, function (reply) {
            if (id !== page.pollId) {
                return
            }
            apply(page.unwrap(reply.value))
        }, function (reply) {
            if (id !== page.pollId) {
                return
            }
            apply("")
        })
    }

    function beginPoll() {
        const id = ++page.pollId
        const box = {
            "n": 0,
            "active": "",
            "sub": "",
            "condition": "",
            "result": "",
            "stamp": "0",
            "checked": "0",
            "timerCondition": "",
            "timerChecked": "0"
        }
        function got(field, value) {
            if (id !== page.pollId) {
                return
            }
            box[field] = value
            box.n += 1
            if (box.n < 8) {
                return
            }
            const running = box.active === "activating" || box.active === "active"
                || box.active === "reloading" || box.active === "deactivating"
                || box.sub === "start-pre" || box.sub === "start" || box.sub === "running" || box.sub === "start-post"
            if (running) {
                page.sawDownload = true
            }
            page.activeState = box.active
            page.subState = box.sub
            page.conditionResult = box.condition
            page.serviceResult = box.result
            page.exitStamp = box.stamp
            page.conditionStamp = box.checked
            page.timerCondition = box.timerCondition
            page.timerConditionStamp = box.timerChecked
            page.tick = Date.now()
            page.statusKnown = true
        }
        const svc = page.servicePath
        page.ask(svc, "org.freedesktop.systemd1.Unit", "ActiveState", function (v) { got("active", v) }, id)
        page.ask(svc, "org.freedesktop.systemd1.Unit", "SubState", function (v) { got("sub", v) }, id)
        page.ask(svc, "org.freedesktop.systemd1.Unit", "ConditionResult", function (v) { got("condition", v) }, id)
        page.ask(svc, "org.freedesktop.systemd1.Service", "Result", function (v) { got("result", v) }, id)
        page.ask(svc, "org.freedesktop.systemd1.Service", "ExecMainExitTimestamp", function (v) { got("stamp", v) }, id)
        page.ask(svc, "org.freedesktop.systemd1.Unit", "ConditionTimestamp", function (v) { got("checked", v) }, id)
        page.ask(page.timerPath, "org.freedesktop.systemd1.Unit", "ConditionResult", function (v) { got("timerCondition", v) }, id)
        page.ask(page.timerPath, "org.freedesktop.systemd1.Unit", "ConditionTimestamp", function (v) { got("timerChecked", v) }, id)
    }

    Component.onCompleted: openedAt = Date.now()

    Timer {
        interval: 1500
        repeat: true
        running: true
        triggeredOnStart: true
        onTriggered: page.beginPoll()
    }

    topContent: [
        Item {
            id: iconBox
            Layout.alignment: Qt.AlignHCenter
            Layout.topMargin: Kirigami.Units.largeSpacing
            implicitWidth: Kirigami.Units.iconSizes.huge
            implicitHeight: Kirigami.Units.iconSizes.huge + Kirigami.Units.gridUnit * 2

            Kirigami.Icon {
                id: statusIcon
                anchors.horizontalCenter: parent.horizontalCenter
                width: Kirigami.Units.iconSizes.huge
                height: Kirigami.Units.iconSizes.huge
                source: page.phase === "failed" ? "dialog-warning" : page.phase === "waiting" ? "network-disconnect" : page.downloading ? "download" : "checkmark"
                transform: Translate {
                    id: downloadShift
                    y: 0
                }
            }

            SequentialAnimation {
                running: page.downloading
                loops: Animation.Infinite
                onRunningChanged: if (!running) downloadShift.y = 0
                NumberAnimation {
                    target: downloadShift
                    property: "y"
                    from: 0
                    to: Kirigami.Units.gridUnit * 1.7
                    duration: 650
                    easing.type: Easing.InOutQuad
                }
                NumberAnimation {
                    target: downloadShift
                    property: "y"
                    from: Kirigami.Units.gridUnit * 1.7
                    to: 0
                    duration: 650
                    easing.type: Easing.InOutQuad
                }
            }
        },
        Item {
            id: track
            Layout.alignment: Qt.AlignHCenter
            Layout.fillWidth: true
            Layout.maximumWidth: Kirigami.Units.gridUnit * 24
            Layout.topMargin: Kirigami.Units.largeSpacing
            implicitHeight: Math.max(8, Math.round(Kirigami.Units.gridUnit * 0.55))

            Rectangle {
                anchors.fill: parent
                radius: height / 2
                color: Qt.rgba(Kirigami.Theme.textColor.r, Kirigami.Theme.textColor.g, Kirigami.Theme.textColor.b, 0.14)
            }

            Rectangle {
                id: chunk
                height: track.height
                radius: height / 2
                color: Kirigami.Theme.highlightColor
                width: page.downloading ? Math.max(28, track.width * 0.36) : track.width
                x: 0

                SequentialAnimation on x {
                    running: page.downloading && track.width > chunk.width
                    loops: Animation.Infinite
                    onRunningChanged: if (!running) chunk.x = 0
                    NumberAnimation {
                        from: 0
                        to: Math.max(0, track.width - chunk.width)
                        duration: 850
                        easing.type: Easing.InOutQuad
                    }
                    NumberAnimation {
                        from: Math.max(0, track.width - chunk.width)
                        to: 0
                        duration: 850
                        easing.type: Easing.InOutQuad
                    }
                }
            }
        },
        QQC2.Label {
            Layout.fillWidth: true
            Layout.topMargin: Kirigami.Units.largeSpacing
            Layout.leftMargin: Kirigami.Units.largeSpacing
            Layout.rightMargin: Kirigami.Units.largeSpacing
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.WordWrap
            font.pixelSize: page.bodyPx
            font.weight: Font.Medium
            text: page.phase === "waiting"
                ? i18nc("@info", "Firefox and the other Flatpak applications could not be downloaded yet. Connect to the internet and they install on their own within a few minutes.")
                : page.phase === "failed"
                ? i18nc("@info", "The download did not finish. It will try again the next time the computer starts.")
                : page.downloading
                    ? i18nc("@info", "Firefox and the other Flatpak applications are downloading in the background. They appear in the menu when the download finishes. You can keep using the desktop.")
                    : i18nc("@info", "Firefox and the other Flatpak applications are installed. Open them from the application menu.")
        }
    ]
}
