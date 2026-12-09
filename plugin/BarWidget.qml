import QtQuick
import Quickshell
import Quickshell.Io
import qs.Commons
import qs.Commons as Commons
import qs.Ui
import "Sanitize.js" as Sanitize

BarWidget {
  id: root
  moduleName: "anansi.face-auth"
  implicitWidth: button.implicitWidth
  implicitHeight: button.implicitHeight

  readonly property string currentUser: Sanitize.sanitizeId(Quickshell.env("USER") || Quickshell.env("LOGNAME") || "")
  readonly property color popupText: Commons.Color.popups.text
  readonly property color popupMutedText: Qt.darker(Commons.Color.popups.text, 1.45)

  property bool popupOpen: false
  property bool faceEnabled: false
  property bool daemonOnline: false
  property bool cameraAvailable: false
  property bool strobeAvailable: false
  property bool modelsLoaded: false
  property bool lidClosed: false
  property int enrolledCount: 0
  property string readiness: "offline"
  property var templates: []
  property var lastAuth: null

  property bool scanning: false
  property string activeOperation: ""
  property string actionBannerKind: ""
  property string actionBannerKey: ""
  property var actionBannerParams: ({})

  property string selectedPreset: "front"
  property string confirmDeleteId: ""

  readonly property var presetOptions: [
    { key: "front", label: "Front" },
    { key: "glasses", label: "Glasses" },
    { key: "low_light", label: "Low Light" }
  ]

  readonly property bool canVerify: daemonOnline && faceEnabled && cameraAvailable && strobeAvailable && modelsLoaded && !lidClosed && enrolledCount > 0
  readonly property bool canEnroll: daemonOnline && cameraAvailable && strobeAvailable && modelsLoaded && !lidClosed

  readonly property string barGlyph: {
    if (root.scanning) return "󱗌"
    if (root.readiness === "disabled" || root.readiness === "offline" || root.readiness === "no_strobe" || root.readiness === "no_models") {
      return "󰦜"
    }
    return "󰱻"
  }

  readonly property bool barUrgent: root.scanning
    || root.readiness === "offline"
    || root.readiness === "no_strobe"
    || root.readiness === "no_models"

  readonly property bool barDimmed: !root.scanning
    && (root.readiness === "disabled" || root.readiness === "unenrolled" || root.readiness === "lid_closed")

  readonly property string readinessLabel: strings.t("readiness." + root.readiness, strings.t("readiness.offline"))

  readonly property color readinessAccent: {
    if (root.readiness === "active") return Commons.Color.accent
    if (root.readiness === "offline" || root.readiness === "no_strobe" || root.readiness === "no_models") return Commons.Color.urgent
    if (root.readiness === "unenrolled" || root.readiness === "lid_closed") return Commons.Color.warning
    return Commons.Color.muted
  }

  readonly property color bannerAccent: {
    if (root.actionBannerKind === "success") return Commons.Color.accent
    if (root.actionBannerKind === "warning") return Commons.Color.warning
    return Commons.Color.urgent
  }

  readonly property string formattedBannerText: {
    var k = root.actionBannerKey
    var p = root.actionBannerParams || ({})
    if (!k) return ""
    if (k === "banner.verifyMatched") {
      var scoreStr = Sanitize.formatScorePercent(p.score, root.formatNum)
      var latStr = Commons.I18n.formatNumber(p.latencyMs || 0, 0)
      if (p.label) return strings.t("banner.verifyMatched").arg(p.label).arg(scoreStr).arg(latStr)
      return strings.t("banner.verifyMatchedNoLabel").arg(scoreStr).arg(latStr)
    }
    if (k === "banner.verifyRejected") {
      if (p.score !== null && p.score !== undefined) {
        return strings.t("banner.verifyRejected")
          .arg(Sanitize.formatScorePercent(p.score, root.formatNum))
          .arg(Commons.I18n.formatNumber(p.latencyMs || 0, 0))
      }
      return strings.t("banner.verifyRejectedNoScore")
    }
    if (k === "banner.verifyCooldown") {
      var secs = Math.max(0.1, (Number(p.retryAfterMs) || 1000) / 1000)
      return strings.t("banner.verifyCooldown").arg(Commons.I18n.formatNumber(secs, 1))
    }
    if (k === "banner.enrolled") {
      return strings.t("banner.enrolled")
        .arg(p.label || "")
        .arg(Commons.I18n.formatNumber(p.samples || 0, 0))
        .arg(Commons.I18n.formatNumber(p.latencyMs || 0, 0))
    }
    if (k === "banner.error") {
      return strings.t("banner.error").arg(p.detail || "")
    }
    return strings.t(k)
  }

  readonly property string rawTooltip: root.scanning
    ? strings.t("tooltip.scanning")
    : strings.t("tooltip.status").arg(root.readinessLabel)

  readonly property string lastAuthLine: {
    var rec = root.lastAuth
    if (!rec) return ""
    var resKey = "lastAuth.result." + rec.result
    var resText = strings.t(resKey, strings.t("lastAuth.result.unknown"))
    var scoreText = rec.score !== null ? Sanitize.formatScorePercent(rec.score, root.formatNum) : "—"
    var latText = rec.latencyMs !== null ? Commons.I18n.formatNumber(rec.latencyMs, 0) : "0"
    var dateText = root.formatLocalizedDate(rec.timestamp)
    if (dateText !== "") {
      return strings.t("lastAuth.summary").arg(resText).arg(scoreText).arg(latText).arg(dateText)
    }
    return strings.t("lastAuth.summaryNoDate").arg(resText).arg(scoreText).arg(latText)
  }

  function close() {
    popupOpen = false
  }

  function formatNum(value, decimals) {
    return Commons.I18n.formatNumber(value, decimals)
  }

  function formatLocalizedDate(isoText) {
    var d = Sanitize.parseIsoDate(isoText)
    if (!d) return ""
    var loc = Qt.locale(Commons.I18n.formatLocale)
    return d.toLocaleString(loc, Locale.ShortFormat)
  }

  function selectedPresetLabel() {
    for (var i = 0; i < presetOptions.length; i++) {
      if (presetOptions[i].key === selectedPreset) return presetOptions[i].label
    }
    return "Front"
  }

  function setBanner(kind, key, params) {
    actionBannerKind = kind
    actionBannerKey = key
    actionBannerParams = params || ({})
  }

  function clearBanner() {
    actionBannerKind = ""
    actionBannerKey = ""
    actionBannerParams = ({})
  }

  function refreshStatus() {
    if (!statusProc.running) statusProc.running = true
  }

  function refreshList() {
    if (!listProc.running) listProc.running = true
  }

  function refreshAll() {
    refreshStatus()
    refreshList()
  }

  function applyStatus(raw) {
    var parsed = Sanitize.parseStatusJson(raw)
    daemonOnline = parsed.ok
    faceEnabled = parsed.enabled
    cameraAvailable = parsed.cameraAvailable
    strobeAvailable = parsed.strobeAvailable
    modelsLoaded = parsed.modelsLoaded
    lidClosed = parsed.lidClosed
    enrolledCount = parsed.enrolledCount
    readiness = parsed.readiness
    if (parsed.lastAuth) lastAuth = parsed.lastAuth
    else if (!parsed.ok) lastAuth = null
  }

  function applyList(raw) {
    var parsed = Sanitize.parseListJson(raw)
    if (!parsed.ok) {
      if (!daemonOnline) templates = []
      return
    }
    templates = parsed.templates
    enrolledCount = parsed.count
    if (daemonOnline) {
      readiness = Sanitize.deriveReadiness({
        ok: daemonOnline,
        enabled: faceEnabled,
        lidClosed: lidClosed,
        cameraAvailable: cameraAvailable,
        strobeAvailable: strobeAvailable,
        modelsLoaded: modelsLoaded,
        enrolledCount: enrolledCount
      })
    }
    if (parsed.lastAuth) lastAuth = parsed.lastAuth
    if (confirmDeleteId !== "") {
      var found = false
      for (var i = 0; i < parsed.templates.length; i++) {
        if (parsed.templates[i].id === confirmDeleteId) {
          found = true
          break
        }
      }
      if (!found) confirmDeleteId = ""
    }
  }

  function runAction(opName, argv) {
    if (actionProc.running) return
    confirmDeleteId = ""
    activeOperation = opName
    scanning = true
    actionProc.command = argv
    actionProc.running = true
  }

  function toggleEnabled() {
    if (!daemonOnline || scanning) return
    var nextVal = faceEnabled ? "false" : "true"
    runAction("toggle", ["pkexec", "/usr/bin/omarchy-face-ctl", "set-enabled", nextVal, "--json"])
  }

  function triggerVerify() {
    if (!canVerify || scanning) return
    runAction("verify", ["/usr/bin/omarchy-face-ctl", "verify", "--json"])
  }

  function triggerEnroll() {
    if (!canEnroll || scanning) return
    if (currentUser === "") {
      setBanner("error", "banner.missingUser", {})
      return
    }
    var built = Sanitize.buildLabelArg(selectedPresetLabel())
    if (!built.ok) {
      setBanner("error", "banner.invalidLabel", {})
      return
    }
    var argv = [
      "pkexec", "/usr/bin/omarchy-face-ctl", "enroll",
      "--user", currentUser,
      "--label", built.label,
      "--samples", "3",
      "--json"
    ]
    runAction("enroll", argv)
  }

  function deleteTemplate(tplId) {
    if (!daemonOnline || scanning) return
    if (currentUser === "") {
      setBanner("error", "banner.missingUser", {})
      return
    }
    var safeId = Sanitize.sanitizeId(tplId)
    if (!safeId) return
    var argv = [
      "pkexec", "/usr/bin/omarchy-face-ctl", "delete", safeId,
      "--user", currentUser,
      "--json"
    ]
    runAction("delete", argv)
  }

  function handleActionFinished(op, exitCode, stdoutText, stderrText) {
    scanning = false
    activeOperation = ""

    // Polkit authentication dismissed by user (pkexec exit 126/127 with empty stdout).
    if ((exitCode === 126 || exitCode === 127) && String(stdoutText || "").trim() === "") {
      setBanner("warning", "banner.cancelled", {})
      refreshStatus()
      return
    }

    if (op === "verify") {
      var v = Sanitize.parseVerifyJson(stdoutText)
      if (v.matched) {
        setBanner("success", "banner.verifyMatched", {
          label: v.label,
          score: v.score,
          latencyMs: v.latencyMs
        })
      } else if (v.status === "cooldown" && v.retryAfterMs > 0) {
        setBanner("warning", "banner.verifyCooldown", { retryAfterMs: v.retryAfterMs })
      } else if (v.status === "daemon_unreachable") {
        setBanner("error", "banner.daemonOffline", {})
      } else if (v.status === "no_match" || v.status === "rejected" || v.status === "no_face") {
        setBanner("warning", "banner.verifyRejected", {
          score: v.score,
          latencyMs: v.latencyMs
        })
      } else {
        setBanner("error", "banner.error", {
          detail: v.error || v.status || Sanitize.neutralizeMarkup(stderrText, Sanitize.MAX_ERROR_LEN)
        })
      }
      refreshStatus()
      return
    }

    if (op === "enroll") {
      var e = Sanitize.parseEnrollJson(stdoutText)
      if (e.ok && e.template) {
        setBanner("success", "banner.enrolled", {
          label: e.template.label,
          samples: e.samplesCaptured,
          latencyMs: e.latencyMs
        })
      } else if (e.status === "cancelled") {
        setBanner("warning", "banner.cancelled", {})
      } else if (e.status === "daemon_unreachable") {
        setBanner("error", "banner.daemonOffline", {})
      } else {
        setBanner("error", "banner.error", {
          detail: e.error || e.status || Sanitize.neutralizeMarkup(stderrText, Sanitize.MAX_ERROR_LEN)
        })
      }
      refreshAll()
      return
    }

    if (op === "toggle") {
      var t = Sanitize.parseSetEnabledJson(stdoutText)
      if (t.ok) {
        faceEnabled = t.enabled
        setBanner("success", t.enabled ? "banner.enabledOn" : "banner.enabledOff", {})
      } else if (t.status === "daemon_unreachable") {
        setBanner("error", "banner.daemonOffline", {})
      } else {
        setBanner("error", "banner.error", {
          detail: t.error || t.status || Sanitize.neutralizeMarkup(stderrText, Sanitize.MAX_ERROR_LEN)
        })
      }
      refreshStatus()
      return
    }

    if (op === "delete") {
      var d = Sanitize.parseDeleteJson(stdoutText)
      if (d.ok && d.removed) {
        setBanner("success", "banner.deleted", {})
      } else if (d.status === "daemon_unreachable") {
        setBanner("error", "banner.daemonOffline", {})
      } else {
        setBanner("error", "banner.error", {
          detail: d.error || d.status || Sanitize.neutralizeMarkup(stderrText, Sanitize.MAX_ERROR_LEN)
        })
      }
      refreshAll()
    }
  }

  onPopupOpenChanged: {
    if (popupOpen) {
      refreshAll()
    } else {
      confirmDeleteId = ""
    }
  }

  Component.onCompleted: {
    refreshStatus()
  }

  Commons.Translations {
    id: strings
    directory: Qt.resolvedUrl("i18n")
  }

  Process {
    id: statusProc
    command: ["/usr/bin/omarchy-face-ctl", "status", "--json"]
    stdout: StdioCollector { id: statusStdout; waitForEnd: true }
    onExited: root.applyStatus(statusStdout.text)
  }

  Process {
    id: listProc
    command: ["/usr/bin/omarchy-face-ctl", "list", "--json"]
    stdout: StdioCollector { id: listStdout; waitForEnd: true }
    onExited: root.applyList(listStdout.text)
  }

  Process {
    id: actionProc
    stdout: StdioCollector { id: actionStdout; waitForEnd: true }
    stderr: StdioCollector { id: actionStderr; waitForEnd: true }
    onExited: function(exitCode) {
      root.handleActionFinished(root.activeOperation, exitCode, actionStdout.text, actionStderr.text)
    }
  }

  WidgetButton {
    id: button
    anchors.fill: parent
    bar: root.bar
    text: root.barGlyph
    active: root.barUrgent
    dimmed: root.barDimmed
    tooltipText: Sanitize.neutralizeMarkup(root.rawTooltip, Sanitize.MAX_TOOLTIP_LEN)
    onPressed: function(mouseButton) {
      if (mouseButton === Qt.RightButton) {
        root.refreshStatus()
      } else if (mouseButton === Qt.LeftButton) {
        root.popupOpen = !root.popupOpen
      }
    }
  }

  PopupCard {
    id: popup
    anchorItem: root
    bar: root.bar
    owner: root
    open: root.popupOpen
    contentWidth: popup.fittedContentWidth(Style.space(330))
    contentHeight: popup.fittedContentHeight(column.implicitHeight)

    Column {
      id: column
      width: parent.width
      spacing: Style.space(10)

      // Header: title + readiness pill + refresh button
      Row {
        id: headerRow
        width: parent.width
        spacing: Style.space(6)

        PlainText {
          id: headerIcon
          text: "󰱻"
          font.pixelSize: Style.font.icon
          color: root.popupText
          anchors.verticalCenter: parent.verticalCenter
        }

        PlainText {
          text: strings.t("title")
          font.pixelSize: Style.font.subtitle
          font.bold: true
          width: Math.max(0, headerRow.width - headerIcon.implicitWidth - statusPill.implicitWidth - refreshBtn.implicitWidth - headerRow.spacing * 3)
          anchors.verticalCenter: parent.verticalCenter
        }

        BorderSurface {
          id: statusPill
          implicitWidth: pillText.implicitWidth + Style.space(14)
          implicitHeight: pillText.implicitHeight + Style.space(6)
          radius: Style.cornerRadius > 0 ? implicitHeight / 2 : 0
          color: Util.alpha(root.readinessAccent, 0.16)
          borderSpec: Border.controlSpec("normal", root.readinessAccent, root.readinessAccent)
          anchors.verticalCenter: parent.verticalCenter

          PlainText {
            id: pillText
            anchors.centerIn: parent
            text: root.readinessLabel
            font.pixelSize: Style.font.caption
            font.bold: true
            color: root.readinessAccent
          }
        }

        Button {
          id: refreshBtn
          iconText: "󰑐"
          iconSize: Style.font.body
          iconSpinning: statusProc.running || listProc.running
          foreground: root.popupText
          horizontalPadding: Style.space(6)
          verticalPadding: Style.space(4)
          tooltipText: Sanitize.neutralizeMarkup(strings.t("tooltip.refresh"), Sanitize.MAX_TOOLTIP_LEN)
          anchors.verticalCenter: parent.verticalCenter
          onClicked: root.refreshAll()
        }
      }

      // Enable / Disable row
      Row {
        id: toggleRow
        width: parent.width
        spacing: Style.space(8)

        Column {
          width: Math.max(0, toggleRow.width - enableSwitch.implicitWidth - toggleRow.spacing)
          spacing: Style.space(2)
          anchors.verticalCenter: parent.verticalCenter

          PlainText {
            width: parent.width
            text: strings.t("toggle.label")
            font.pixelSize: Style.font.body
            font.bold: true
          }

          PlainText {
            width: parent.width
            text: strings.t("toggle.hint")
            font.pixelSize: Style.font.caption
            color: root.popupMutedText
          }
        }

        ToggleSwitch {
          id: enableSwitch
          checked: root.faceEnabled
          busy: root.scanning || !root.daemonOnline
          interactive: root.daemonOnline && !root.scanning
          foreground: root.popupText
          accent: Commons.Color.accent
          anchors.verticalCenter: parent.verticalCenter
          onToggled: root.toggleEnabled()
        }
      }

      PanelSeparator {
        width: parent.width
        foreground: root.popupText
      }

      // Primary actions: Test Verify & Enroll Face
      Row {
        id: actionsRow
        width: parent.width
        spacing: Style.space(8)

        Button {
          width: Math.floor((actionsRow.width - actionsRow.spacing) / 2)
          iconText: root.activeOperation === "verify" ? "󱗌" : "󰱻"
          text: root.activeOperation === "verify" ? strings.t("action.verifying") : strings.t("action.verify")
          foreground: root.popupText
          bordered: true
          enabled: root.canVerify && !root.scanning
          opacity: enabled ? 1.0 : 0.45
          onClicked: root.triggerVerify()
        }

        Button {
          width: actionsRow.width - actionsRow.spacing - Math.floor((actionsRow.width - actionsRow.spacing) / 2)
          iconText: "󰐕"
          text: root.activeOperation === "enroll" ? strings.t("action.enrolling") : strings.t("action.enroll")
          foreground: root.popupText
          bordered: true
          enabled: root.canEnroll && !root.scanning
          opacity: enabled ? 1.0 : 0.45
          onClicked: root.triggerEnroll()
        }
      }

      // Preset label chips for enrollment
      Column {
        width: parent.width
        spacing: Style.space(4)

        PlainText {
          width: parent.width
          text: strings.t("enroll.presetLabel")
          font.pixelSize: Style.font.caption
          color: root.popupMutedText
        }

        Row {
          id: presetRow
          width: parent.width
          spacing: Style.space(6)

          Repeater {
            model: root.presetOptions

            Button {
              required property var modelData
              width: Math.floor((presetRow.width - presetRow.spacing * (root.presetOptions.length - 1)) / root.presetOptions.length)
              text: strings.t("preset." + modelData.key, modelData.label)
              fontSize: Style.font.bodySmall
              foreground: root.popupText
              bordered: true
              selected: root.selectedPreset === modelData.key
              horizontalPadding: Style.space(6)
              verticalPadding: Style.space(4)
              enabled: !root.scanning
              onClicked: root.selectedPreset = modelData.key
            }
          }
        }
      }

      // Live action result banner (motion follows Omarchy guidelines: 180ms in / 120ms out, scale 0.97..1)
      BorderSurface {
        id: resultBanner
        readonly property bool shown: root.actionBannerKey !== ""
        visible: shown || opacity > 0.01
        width: parent.width
        implicitHeight: shown ? bannerRow.implicitHeight + Style.space(12) : 0
        height: implicitHeight
        radius: Style.cornerRadius
        color: Util.alpha(root.bannerAccent, 0.14)
        borderSpec: Border.controlSpec("normal", root.bannerAccent, root.bannerAccent)
        opacity: shown ? 1 : 0
        scale: shown ? 1 : 0.97

        Behavior on opacity {
          NumberAnimation {
            duration: Style.duration(resultBanner.shown ? 180 : 120)
            easing.type: Easing.OutCubic
          }
        }

        Behavior on scale {
          NumberAnimation {
            duration: Style.duration(resultBanner.shown ? 180 : 120)
            easing.type: Easing.Bezier
            easing.bezierCurve: Style.easeOut
          }
        }

        Row {
          id: bannerRow
          anchors.left: parent.left
          anchors.right: parent.right
          anchors.verticalCenter: parent.verticalCenter
          anchors.leftMargin: Style.space(10)
          anchors.rightMargin: Style.space(6)
          spacing: Style.space(6)

          PlainText {
            width: Math.max(0, bannerRow.width - closeBannerBtn.implicitWidth - bannerRow.spacing)
            text: root.formattedBannerText
            font.pixelSize: Style.font.bodySmall
            color: root.popupText
            wrapMode: Text.Wrap
            elide: Text.ElideNone
            anchors.verticalCenter: parent.verticalCenter
          }

          Button {
            id: closeBannerBtn
            iconText: "󰅖"
            iconSize: Style.font.bodySmall
            foreground: root.popupText
            horizontalPadding: Style.space(4)
            verticalPadding: Style.space(4)
            anchors.verticalCenter: parent.verticalCenter
            onClicked: root.clearBanner()
          }
        }
      }

      PanelSeparator {
        width: parent.width
        foreground: root.popupText
      }

      // Enrolled templates section
      Column {
        id: templatesSection
        width: parent.width
        spacing: Style.space(6)

        PlainText {
          width: parent.width
          text: strings.tn("templates.count", root.templates.length).arg(Commons.I18n.formatNumber(root.templates.length, 0))
          font.pixelSize: Style.font.bodySmall
          font.bold: true
          color: root.popupMutedText
        }

        PlainText {
          width: parent.width
          visible: root.templates.length === 0
          text: strings.t("templates.empty")
          font.pixelSize: Style.font.bodySmall
          color: root.popupMutedText
        }

        Repeater {
          model: root.templates

          BorderSurface {
            id: templateRow
            required property var modelData
            readonly property bool confirming: root.confirmDeleteId === modelData.id

            width: templatesSection.width
            implicitHeight: rowContent.implicitHeight + Style.space(10)
            height: implicitHeight
            radius: Style.cornerRadius
            color: Style.normalFillFor(root.popupText, Commons.Color.accent)
            borderSpec: Border.controlSpec("normal", root.popupText, Commons.Color.accent)

            Row {
              id: rowContent
              anchors.left: parent.left
              anchors.right: parent.right
              anchors.verticalCenter: parent.verticalCenter
              anchors.leftMargin: Style.space(10)
              anchors.rightMargin: Style.space(6)
              spacing: Style.space(8)

              Column {
                width: Math.max(0, rowContent.width - deleteBtn.implicitWidth - rowContent.spacing)
                spacing: Style.space(2)
                anchors.verticalCenter: parent.verticalCenter

                PlainText {
                  width: parent.width
                  text: templateRow.modelData.label
                  font.pixelSize: Style.font.bodySmall
                  font.bold: true
                }

                PlainText {
                  width: parent.width
                  text: {
                    var formatted = root.formatLocalizedDate(templateRow.modelData.createdAt)
                    return formatted !== "" ? formatted : strings.t("templates.noDate")
                  }
                  font.pixelSize: Style.font.caption
                  color: root.popupMutedText
                }
              }

              Button {
                id: deleteBtn
                iconText: templateRow.confirming ? "󰀪" : "󰧧"
                text: templateRow.confirming ? strings.t("templates.confirmDelete") : ""
                fontSize: Style.font.caption
                iconSize: Style.font.body
                foreground: templateRow.confirming ? Commons.Color.urgent : root.popupText
                accent: templateRow.confirming ? Commons.Color.urgent : Commons.Color.accent
                bordered: templateRow.confirming
                horizontalPadding: Style.space(6)
                verticalPadding: Style.space(4)
                tooltipText: Sanitize.neutralizeMarkup(
                  templateRow.confirming ? strings.t("templates.confirmDelete") : strings.t("templates.delete"),
                  Sanitize.MAX_TOOLTIP_LEN
                )
                enabled: !root.scanning
                anchors.verticalCenter: parent.verticalCenter
                onClicked: {
                  if (templateRow.confirming) {
                    root.confirmDeleteId = ""
                    root.deleteTemplate(templateRow.modelData.id)
                  } else {
                    root.confirmDeleteId = templateRow.modelData.id
                  }
                }
              }
            }
          }
        }
      }

      PanelSeparator {
        width: parent.width
        visible: root.lastAuth !== null
        foreground: root.popupText
      }

      // Last authentication footer
      Column {
        width: parent.width
        spacing: Style.space(2)
        visible: root.lastAuth !== null

        PlainText {
          width: parent.width
          text: strings.t("lastAuth.header")
          font.pixelSize: Style.font.caption
          color: root.popupMutedText
        }

        PlainText {
          width: parent.width
          text: root.lastAuthLine
          font.pixelSize: Style.font.bodySmall
          color: root.popupText
        }
      }
    }
  }
}
