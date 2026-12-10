#!/usr/bin/env python3
"""Deterministically integrates active-IR face authentication into a cloned anansi.lock plugin."""

import argparse
import json
import shutil
import sys
from pathlib import Path

MARKER = "// [omarchy-face-auth]"
SCRIPT_DIR = Path(__file__).resolve().parent


def replace_once(content: str, target: str, replacement: str, label: str) -> str:
    count = content.count(target)
    if count != 1:
        raise RuntimeError(
            f"Patch anchor '{label}' expected exactly 1 match, found {count}"
        )
    return content.replace(target, replacement, 1)


def copy_assets(target_dir: Path) -> None:
    src_model = SCRIPT_DIR / "FaceAuthModel.js"
    if not src_model.is_file():
        raise RuntimeError(f"Missing source model: {src_model}")
    shutil.copyfile(src_model, target_dir / "FaceAuthModel.js")

    src_i18n = SCRIPT_DIR / "i18n"
    dst_i18n = target_dir / "i18n"
    dst_i18n.mkdir(parents=True, exist_ok=True)
    for catalog in sorted(src_i18n.glob("*.json")):
        shutil.copyfile(catalog, dst_i18n / catalog.name)


def patch_service_qml(service_path: Path) -> bool:
    text = service_path.read_text(encoding="utf-8")
    if MARKER in text:
        return False

    # 1. Import FaceAuthModel.js
    text = replace_once(
        text,
        'import "FingerprintModel.js" as FingerprintModel\n',
        'import "FingerprintModel.js" as FingerprintModel\n'
        f'{MARKER}\n'
        'import "FaceAuthModel.js" as FaceAuthModel\n',
        "Service.qml import",
    )

    # 2. Face auth state properties
    text = replace_once(
        text,
        "  property bool strandedLockResolved: false\n",
        "  property bool strandedLockResolved: false\n"
        f"  {MARKER} face-auth state\n"
        "  property var faceState: FaceAuthModel.createInitialState(false)\n"
        "  readonly property bool faceConfigured: faceState.available\n"
        "  readonly property string facePhase: faceState.phase\n"
        "  readonly property string faceOutcome: faceState.lastOutcome\n"
        "  readonly property bool faceAuthenticating: faceState.phase === \"scanning\"\n"
        "  property bool faceCooldownNotice: false\n",
        "Service.qml properties",
    )

    # 3. Authenticating aggregate (idleBlankTimer still gates ONLY on authenticatingPassword)
    text = replace_once(
        text,
        "  readonly property bool authenticating: authenticatingPassword || fingerprintAuthenticating\n",
        "  readonly property bool authenticating: authenticatingPassword || fingerprintAuthenticating || faceAuthenticating\n",
        "Service.qml authenticating",
    )

    # 4. Face auth helper methods after refreshFingerprintStatus()
    face_helpers = """  function refreshFingerprintStatus() {
    if (!fingerprintCheckProc.running) fingerprintCheckProc.running = true
  }

  // [omarchy-face-auth] face-auth lifecycle helpers
  function refreshFaceStatus() {
    if (!faceCheckProc.running) faceCheckProc.running = true
  }

  function applyFaceProbe(text) {
    var status = FaceAuthModel.classifyProbeJson(text)
    executeFaceAction(FaceAuthModel.onProbeResult(faceState, status))
  }

  function executeFaceAction(res) {
    if (!res) return
    faceState = res.state
    if (res.action === "abort") {
      faceResumeSettleTimer.stop()
      faceAttemptTimer.stop()
      faceCooldownTimer.stop()
      faceCooldownNotice = false
      if (facePam.active) facePam.abort()
      return
    }
    if (res.action === "schedule_resume") {
      faceCooldownTimer.stop()
      faceCooldownNotice = false
      faceAttemptTimer.stop()
      if (facePam.active) facePam.abort()
      faceResumeSettleTimer.interval = res.delayMs || FaceAuthModel.RESUME_SETTLE_MS
      faceResumeSettleTimer.restart()
      logEvent("face-resume-settle: " + faceResumeSettleTimer.interval + "ms")
      return
    }
    if (res.action === "start_now") {
      faceCooldownTimer.stop()
      faceCooldownNotice = false
      startFacePam()
      return
    }
    if (res.action === "unlock") {
      faceResumeSettleTimer.stop()
      faceAttemptTimer.stop()
      faceCooldownTimer.stop()
      faceCooldownNotice = false
      finishUnlock()
      return
    }
    if (res.action === "cooldown") {
      faceCooldownNotice = true
      faceCooldownTimer.interval = Math.max(1, res.remainingMs || FaceAuthModel.MANUAL_RETRY_COOLDOWN_MS)
      faceCooldownTimer.restart()
    }
  }

  function startFacePam() {
    if (!lockRequested || !sessionLock.secure || !faceConfigured || faceState.paused) {
      if (faceState.phase === "scanning") {
        faceState = FaceAuthModel.onAttemptFinished(faceState, "cancelled", Date.now()).state
      }
      return
    }
    if (facePam.active) return
    logEvent("face-scan-start")
    if (!facePam.start()) {
      executeFaceAction(FaceAuthModel.onAttemptFinished(faceState, "unavailable", Date.now()))
      return
    }
    faceAttemptTimer.restart()
  }

  function beginFaceLock() {
    faceCooldownTimer.stop()
    faceCooldownNotice = false
    executeFaceAction(FaceAuthModel.onLockStarted(faceState))
  }

  function pauseFace() {
    faceCooldownTimer.stop()
    faceCooldownNotice = false
    executeFaceAction(FaceAuthModel.onBlank(faceState, Date.now()))
  }

  function handleFaceWake(fromSuspend, explicitWake) {
    if (!lockRequested) return
    if (!faceConfigured) refreshFaceStatus()
    executeFaceAction(FaceAuthModel.onWake(faceState, Date.now(), !!fromSuspend, !!explicitWake))
  }

  function handleFaceSuspendResume() {
    if (!lockRequested || !faceConfigured) return
    executeFaceAction(FaceAuthModel.onWake(faceState, Date.now(), true))
  }

  function triggerManualFaceAuth() {
    if (!lockRequested) return
    runWake()
    executeFaceAction(FaceAuthModel.onManualRetry(faceState, Date.now()))
  }

  function cancelFaceForPassword() {
    faceCooldownTimer.stop()
    faceCooldownNotice = false
    executeFaceAction(FaceAuthModel.onPasswordTyping(faceState, Date.now()))
  }

  function handleFaceFinished(result) {
    faceAttemptTimer.stop()
    if (result === PamResult.Success && lockRequested) {
      logEvent("face-matched")
      executeFaceAction(FaceAuthModel.onAttemptFinished(faceState, "matched", Date.now()))
      return
    }
    var outcome = result === PamResult.Error ? "unavailable" : "rejected"
    logEvent("face-finished: " + outcome)
    executeFaceAction(FaceAuthModel.onAttemptFinished(faceState, outcome, Date.now()))
  }

  function handleFaceError() {
    faceAttemptTimer.stop()
    logEvent("face-error")
    executeFaceAction(FaceAuthModel.onAttemptFinished(faceState, "unavailable", Date.now()))
  }

  function timeoutFaceAttempt() {
    logEvent("face-timeout")
    if (facePam.active) facePam.abort()
    executeFaceAction(FaceAuthModel.onAttemptFinished(faceState, "timeout", Date.now()))
  }
"""
    text = replace_once(
        text,
        "  function refreshFingerprintStatus() {\n"
        "    if (!fingerprintCheckProc.running) fingerprintCheckProc.running = true\n"
        "  }\n",
        face_helpers,
        "Service.qml refreshFingerprintStatus",
    )

    # 5. Reset face state inside resetAuthenticationState()
    text = replace_once(
        text,
        "    if (passwordPam.active) passwordPam.abort()\n"
        "    if (fingerprintPam.active) fingerprintPam.abort()\n"
        "  }\n",
        "    if (passwordPam.active) passwordPam.abort()\n"
        "    if (fingerprintPam.active) fingerprintPam.abort()\n"
        "    faceResumeSettleTimer.stop()\n"
        "    faceAttemptTimer.stop()\n"
        "    faceCooldownTimer.stop()\n"
        "    faceResumeTimer.stop()\n"
        "    faceCooldownNotice = false\n"
        "    if (facePam.active) facePam.abort()\n"
        "    faceState = FaceAuthModel.onUnlocked(faceState).state\n"
        "  }\n",
        "Service.qml resetAuthenticationState",
    )

    # 6. Arm face on wake (no immediate scan) and probe once on beginLock()
    text = replace_once(
        text,
        "    resetAuthenticationState()\n"
        "    lockRequested = true\n"
        "    armBlankTimer()\n"
        "    logEvent(\"lock-requested\")\n"
        "    queueSessionLock()\n"
        "\n"
        "    Qt.callLater(function() {\n"
        "      root.refreshBackground()\n"
        "      root.refreshFingerprintStatus()\n"
        "    })\n",
        "    resetAuthenticationState()\n"
        "    lockRequested = true\n"
        "    beginFaceLock()\n"
        "    armBlankTimer()\n"
        "    logEvent(\"lock-requested\")\n"
        "    queueSessionLock()\n"
        "\n"
        "    Qt.callLater(function() {\n"
        "      root.refreshBackground()\n"
        "      root.refreshFingerprintStatus()\n"
        "      root.refreshFaceStatus()\n"
        "    })\n",
        "Service.qml beginLock",
    )

    # 7. Handle wake from blank, suspend, or explicit system wake inside runWake()
    text = replace_once(
        text,
        "  function runWake(delayMs) {\n"
        "    if (lockRequested && fingerprintPaused && fingerprintResumeTimer.running\n"
        "        && FingerprintModel.spannedSleep(Date.now() - fingerprintResumeTimer.lastTickMs, fingerprintResumeTimer.interval)) {\n"
        "      fingerprintResumeTimer.stop()\n"
        "      fingerprintSleptWhilePaused = true\n"
        "      delayMs = Math.max(delayMs || 0, idleBlankTimer.resumeMs)\n"
        "    }\n"
        "    if (!wakeProcess.running) wakeProcess.running = true\n"
        "    if (lockRequested) armBlankTimer(delayMs)\n"
        "    resumeFingerprint()\n"
        "    nudgeFingerprint()\n"
        "  }\n",
        "  function runWake(delayMs, explicitWake) {\n"
        "    if (lockRequested && fingerprintPaused && fingerprintResumeTimer.running\n"
        "        && FingerprintModel.spannedSleep(Date.now() - fingerprintResumeTimer.lastTickMs, fingerprintResumeTimer.interval)) {\n"
        "      fingerprintResumeTimer.stop()\n"
        "      fingerprintSleptWhilePaused = true\n"
        "      delayMs = Math.max(delayMs || 0, idleBlankTimer.resumeMs)\n"
        "    }\n"
        "    if (!wakeProcess.running) wakeProcess.running = true\n"
        "    if (lockRequested) armBlankTimer(delayMs)\n"
        "    resumeFingerprint()\n"
        "    nudgeFingerprint()\n"
        "    var faceResumedFromSleep = false\n"
        "    if (lockRequested && faceState.paused && faceResumeTimer.running\n"
        "        && FaceAuthModel.spannedSleep(Date.now() - faceResumeTimer.lastTickMs, faceResumeTimer.interval)) {\n"
        "      faceResumeTimer.stop()\n"
        "      faceResumedFromSleep = true\n"
        "      delayMs = Math.max(delayMs || 0, idleBlankTimer.resumeMs)\n"
        "      armBlankTimer(delayMs)\n"
        "    }\n"
        "    handleFaceWake(faceResumedFromSleep, !!explicitWake)\n"
        "  }\n",
        "Service.qml runWake",
    )

    # 8. Arm face sleep watch on noteSleepRequested() without prematurely marking sleep
    text = replace_once(
        text,
        "  function noteSleepRequested() {\n"
        "    if (!lockRequested || !fingerprintPaused) return\n",
        "  function noteSleepRequested() {\n"
        "    if (lockRequested && (faceConfigured || faceCheckProc.running) && faceState.paused) {\n"
        "      faceResumeTimer.ticksLeft = 20\n"
        "      faceResumeTimer.lastTickMs = Date.now()\n"
        "      faceResumeTimer.restart()\n"
        "    }\n"
        "    if (!lockRequested || !fingerprintPaused) return\n",
        "Service.qml noteSleepRequested",
    )

    # 9. Abort & pause face auth on runBlank()
    text = replace_once(
        text,
        "  function runBlank() {\n"
        "    pauseFingerprint()\n"
        "    if (!blankProcess.running) blankProcess.running = true\n"
        "  }\n",
        "  function runBlank() {\n"
        "    pauseFingerprint()\n"
        "    pauseFace()\n"
        "    if (!blankProcess.running) blankProcess.running = true\n"
        "  }\n",
        "Service.qml runBlank",
    )

    # 10. Cancel active face scan when password is submitted
    text = replace_once(
        text,
        "    runWake()\n"
        "    pendingPassword = password\n",
        "    runWake()\n"
        "    cancelFaceForPassword()\n"
        "    pendingPassword = password\n",
        "Service.qml submitPassword",
    )

    # 11. Wire LockView inside WlSessionLockSurface
    text = replace_once(
        text,
        "        fingerprintConfigured: root.fingerprintConfigured || root.fingerprintUnavailable\n"
        "        fingerprintUnavailable: root.fingerprintUnavailable\n"
        "        authenticatingPassword: root.authenticatingPassword\n"
        "        failureMessage: root.failureMessage\n"
        "        failedAttempts: root.failedAttempts\n"
        "        inputEnabled: root.lockRequested\n"
        "        loadBackground: root.locked\n"
        "        passwordText: root.enteredPassword\n"
        "        onPasswordTextEdited: function(password) { root.enteredPassword = password }\n"
        "        onSubmitPassword: function(password) { root.submitPassword(password) }\n"
        "        onClearFailureRequested: root.failureMessage = \"\"\n"
        "        onWakeRequested: root.runWake()\n",
        "        fingerprintConfigured: root.fingerprintConfigured || root.fingerprintUnavailable\n"
        "        fingerprintUnavailable: root.fingerprintUnavailable\n"
        "        faceConfigured: root.faceConfigured\n"
        "        facePhase: root.facePhase\n"
        "        faceOutcome: root.faceOutcome\n"
        "        faceCooldownNotice: root.faceCooldownNotice\n"
        "        authenticatingPassword: root.authenticatingPassword\n"
        "        failureMessage: root.failureMessage\n"
        "        failedAttempts: root.failedAttempts\n"
        "        inputEnabled: root.lockRequested\n"
        "        loadBackground: root.locked\n"
        "        passwordText: root.enteredPassword\n"
        "        onPasswordTextEdited: function(password) {\n"
        "          root.enteredPassword = password\n"
        "          if (password.length > 0) root.cancelFaceForPassword()\n"
        "        }\n"
        "        onSubmitPassword: function(password) { root.submitPassword(password) }\n"
        "        onClearFailureRequested: root.failureMessage = \"\"\n"
        "        onWakeRequested: root.runWake()\n"
        "        onFaceRetryRequested: root.triggerManualFaceAuth()\n",
        "Service.qml lockSurface LockView",
    )

    # 12. Wire LockView inside previewWindow
    text = replace_once(
        text,
        "      fingerprintConfigured: root.fingerprintConfigured || root.fingerprintUnavailable\n"
        "      fingerprintUnavailable: root.fingerprintUnavailable\n"
        "      authenticatingPassword: false\n",
        "      fingerprintConfigured: root.fingerprintConfigured || root.fingerprintUnavailable\n"
        "      fingerprintUnavailable: root.fingerprintUnavailable\n"
        "      faceConfigured: root.faceConfigured\n"
        "      facePhase: \"waiting_for_wake\"\n"
        "      faceOutcome: \"none\"\n"
        "      faceCooldownNotice: false\n"
        "      authenticatingPassword: false\n",
        "Service.qml previewWindow LockView",
    )

    # 13. Add facePam PamContext right after fingerprintPam
    text = replace_once(
        text,
        "  PamContext {\n"
        "    id: fingerprintPam\n"
        "    config: \"omarchy-lock-fingerprint\"\n"
        "    user: root.userName\n"
        "\n"
        "    onPamMessage: {\n"
        "      if (!messageIsError) root.noteFingerprintReachedDevice()\n"
        "    }\n"
        "\n"
        "    onCompleted: function(result) {\n"
        "      root.handleFingerprintFinished(result)\n"
        "    }\n"
        "\n"
        "    onError: function(error) {\n"
        "      root.settleFingerprintAttempt(true)\n"
        "    }\n"
        "  }\n",
        "  PamContext {\n"
        "    id: fingerprintPam\n"
        "    config: \"omarchy-lock-fingerprint\"\n"
        "    user: root.userName\n"
        "\n"
        "    onPamMessage: {\n"
        "      if (!messageIsError) root.noteFingerprintReachedDevice()\n"
        "    }\n"
        "\n"
        "    onCompleted: function(result) {\n"
        "      root.handleFingerprintFinished(result)\n"
        "    }\n"
        "\n"
        "    onError: function(error) {\n"
        "      root.settleFingerprintAttempt(true)\n"
        "    }\n"
        "  }\n"
        "\n"
        "  PamContext {\n"
        "    id: facePam\n"
        "    config: \"omarchy-lock-face\"\n"
        "    user: root.userName\n"
        "\n"
        "    onCompleted: function(result) {\n"
        "      root.handleFaceFinished(result)\n"
        "    }\n"
        "\n"
        "    onError: function(error) {\n"
        "      root.handleFaceError()\n"
        "    }\n"
        "  }\n",
        "Service.qml facePam",
    )

    # 14. Add face auth timers right after fingerprintReachTimer
    face_timers = """  Timer {
    id: fingerprintReachTimer
    interval: FingerprintModel.REACH_TIMEOUT_MS
    repeat: false
    onTriggered: root.timeoutFingerprintReach()
  }

  Timer {
    id: faceResumeSettleTimer
    interval: FaceAuthModel.RESUME_SETTLE_MS
    repeat: false
    onTriggered: root.executeFaceAction(FaceAuthModel.onResumeSettleElapsed(root.faceState))
  }

  Timer {
    id: faceAttemptTimer
    interval: FaceAuthModel.ATTEMPT_TIMEOUT_MS
    repeat: false
    onTriggered: root.timeoutFaceAttempt()
  }

  Timer {
    id: faceCooldownTimer
    interval: FaceAuthModel.MANUAL_RETRY_COOLDOWN_MS
    repeat: false
    onTriggered: root.faceCooldownNotice = false
  }

  Timer {
    id: faceSleepWatch
    interval: 1000
    repeat: true
    running: root.lockRequested && root.faceConfigured && (!root.faceState.paused || root.faceAuthenticating)
    property double lastTickMs: 0
    onRunningChanged: lastTickMs = Date.now()
    onTriggered: {
      var now = Date.now()
      var slept = FaceAuthModel.spannedSleep(now - lastTickMs, interval)
      lastTickMs = now
      if (slept) root.handleFaceSuspendResume()
    }
  }

  Timer {
    id: faceResumeTimer
    interval: 1000
    repeat: true
    property int ticksLeft: 0
    property double lastTickMs: 0
    onTriggered: {
      var now = Date.now()
      var slept = FaceAuthModel.spannedSleep(now - lastTickMs, interval)
      lastTickMs = now
      if (slept && root.lockRequested && (root.faceConfigured || faceCheckProc.running) && root.faceState.paused) {
        stop()
        root.executeFaceAction(FaceAuthModel.onSleepDetected(root.faceState, now))
        root.runWake(idleBlankTimer.resumeMs)
      } else if (slept || !root.lockRequested || !root.faceState.paused || --ticksLeft <= 0) {
        stop()
      }
    }
  }
"""
    text = replace_once(
        text,
        "  Timer {\n"
        "    id: fingerprintReachTimer\n"
        "    interval: FingerprintModel.REACH_TIMEOUT_MS\n"
        "    repeat: false\n"
        "    onTriggered: root.timeoutFingerprintReach()\n"
        "  }\n",
        face_timers,
        "Service.qml face timers",
    )

    # 15. Add faceCheckProc right after fingerprintCheckProc
    face_probe_proc = """  Process {
    id: fingerprintCheckProc
    command: ["bash", "-c", "if [[ -f /etc/pam.d/omarchy-lock-fingerprint ]] && command -v fprintd-list >/dev/null 2>&1; then LC_ALL=C fprintd-list \\"$USER\\" 2>&1; else echo no; fi"]
    stdout: StdioCollector { id: fingerprintCheckStdout; waitForEnd: true }
    onExited: root.applyFingerprintProbe(fingerprintCheckStdout.text)
  }

  Process {
    id: faceCheckProc
    command: ["bash", "-c", "if [[ -f /etc/pam.d/omarchy-lock-face ]] && [[ -x /usr/bin/omarchy-face-ctl ]]; then out=$(/usr/bin/omarchy-face-ctl status --json 2>/dev/null); if [[ -n \\"$out\\" ]]; then printf '%s\\\\n' \\"$out\\"; else echo '{\\"ok\\":false,\\"status\\":\\"daemon_unreachable\\"}'; fi; else echo '{\\"ok\\":false,\\"status\\":\\"missing_pam\\"}'; fi"]
    stdout: StdioCollector { id: faceCheckStdout; waitForEnd: true }
    onExited: root.applyFaceProbe(faceCheckStdout.text)
  }
"""
    text = replace_once(
        text,
        '  Process {\n'
        '    id: fingerprintCheckProc\n'
        '    command: ["bash", "-c", "if [[ -f /etc/pam.d/omarchy-lock-fingerprint ]] && command -v fprintd-list >/dev/null 2>&1; then LC_ALL=C fprintd-list \\"$USER\\" 2>&1; else echo no; fi"]\n'
        '    stdout: StdioCollector { id: fingerprintCheckStdout; waitForEnd: true }\n'
        '    onExited: root.applyFingerprintProbe(fingerprintCheckStdout.text)\n'
        '  }\n',
        face_probe_proc,
        "Service.qml faceCheckProc",
    )

    # 16. Notify face auth if idleBlankTimer catches the suspend wall-clock jump
    text = replace_once(
        text,
        "      if (Date.now() - armedAt > interval + 2000) {\n"
        "        root.armBlankTimer(resumeMs)\n"
        "        return\n"
        "      }\n",
        "      if (Date.now() - armedAt > interval + 2000) {\n"
        "        root.armBlankTimer(resumeMs)\n"
        "        root.handleFaceSuspendResume()\n"
        "        return\n"
        "      }\n",
        "Service.qml idleBlankTimer resume jump",
    )

    # 17. Wake face auth when a blanked display returns (detecting suspend jump if pending)
    text = replace_once(
        text,
        "      if (screens > root.knownScreenCount) {\n"
        "        root.resumeFingerprint()\n"
        "        if (root.lockRequested) root.armBlankTimer()\n"
        "      }\n",
        "      if (screens > root.knownScreenCount) {\n"
        "        root.resumeFingerprint()\n"
        "        var faceResumedFromSleep = root.lockRequested && root.faceState.paused && faceResumeTimer.running\n"
        "          && FaceAuthModel.spannedSleep(Date.now() - faceResumeTimer.lastTickMs, faceResumeTimer.interval)\n"
        "        if (faceResumedFromSleep) faceResumeTimer.stop()\n"
        "        root.handleFaceWake(faceResumedFromSleep)\n"
        "        if (root.lockRequested) root.armBlankTimer(faceResumedFromSleep ? idleBlankTimer.resumeMs : undefined)\n"
        "      }\n",
        "Service.qml onScreensChanged",
    )

    # 18. Probe face status once at startup
    text = replace_once(
        text,
        "  Component.onCompleted: {\n"
        "    knownScreenCount = realScreenCount()\n"
        "    refreshBackground()\n"
        "    refreshFingerprintStatus()\n"
        "    checkStrandedLock()\n"
        "  }\n",
        "  Component.onCompleted: {\n"
        "    knownScreenCount = realScreenCount()\n"
        "    refreshBackground()\n"
        "    refreshFingerprintStatus()\n"
        "    refreshFaceStatus()\n"
        "    checkStrandedLock()\n"
        "  }\n",
        "Service.qml Component.onCompleted",
    )

    # 19. Signal explicit system wake in ShellIpc.wake(), report face auth fields in status(), & refresh in preview()
    text = replace_once(
        text,
        "    function wake(): string {\n"
        "      if (!root.currentlyLocked()) return \"unlocked\"\n"
        "      root.runWake()\n"
        "      return \"ok\"\n"
        "    }\n",
        "    function wake(): string {\n"
        "      if (!root.currentlyLocked()) return \"unlocked\"\n"
        "      root.runWake(undefined, true)\n"
        "      return \"ok\"\n"
        "    }\n",
        "Service.qml ShellIpc.wake",
    )

    text = replace_once(
        text,
        "        fingerprint: root.fingerprintConfigured,\n"
        "        fingerprintUnavailable: root.fingerprintUnavailable,\n",
        "        fingerprint: root.fingerprintConfigured,\n"
        "        fingerprintUnavailable: root.fingerprintUnavailable,\n"
        "        faceAuth: root.faceConfigured,\n"
        "        facePhase: root.facePhase,\n"
        "        faceAuthenticating: root.faceAuthenticating,\n",
        "Service.qml ShellIpc.status",
    )

    text = replace_once(
        text,
        "    function preview(): string {\n"
        "      root.refreshBackground()\n"
        "      root.refreshFingerprintStatus()\n"
        "      root.previewVisible = true\n"
        "      return \"ok\"\n"
        "    }\n",
        "    function preview(): string {\n"
        "      root.refreshBackground()\n"
        "      root.refreshFingerprintStatus()\n"
        "      root.refreshFaceStatus()\n"
        "      root.previewVisible = true\n"
        "      return \"ok\"\n"
        "    }\n",
        "Service.qml ShellIpc.preview",
    )

    service_path.write_text(text, encoding="utf-8")
    return True


def patch_lock_view_qml(view_path: Path) -> bool:
    text = view_path.read_text(encoding="utf-8")
    if MARKER in text:
        return False

    # 1. Add face auth properties
    text = replace_once(
        text,
        "  property bool fingerprintUnavailable: false\n",
        "  property bool fingerprintUnavailable: false\n"
        f"  {MARKER} face-auth properties\n"
        "  property bool faceConfigured: false\n"
        "  property string facePhase: \"idle\"\n"
        "  property string faceOutcome: \"none\"\n"
        "  property bool faceCooldownNotice: false\n"
        "  readonly property bool faceScanning: facePhase === \"scanning\" || facePhase === \"settling_resume\"\n",
        "LockView.qml properties",
    )

    # 2. Add faceRetryRequested signal + translations
    text = replace_once(
        text,
        "  signal wakeRequested()\n",
        "  signal wakeRequested()\n"
        "  signal faceRetryRequested()\n"
        "\n"
        "  Commons.Translations {\n"
        "    id: faceStrings\n"
        "    directory: Qt.resolvedUrl(\"i18n\")\n"
        "  }\n",
        "LockView.qml signal and translations",
    )

    # 2b. Pressing Enter on an empty password box triggers manual face auth when configured and idle
    text = replace_once(
        text,
        "        onAccepted: {\n"
        "          var submitted = root.passwordText\n"
        "          root.passwordTextEdited(\"\")\n"
        "          if (submitted.length > 0) root.submitPassword(submitted)\n"
        "        }\n",
        "        onAccepted: {\n"
        "          var submitted = root.passwordText\n"
        "          root.passwordTextEdited(\"\")\n"
        "          if (submitted.length > 0) {\n"
        "            root.submitPassword(submitted)\n"
        "          } else if (root.faceConfigured && !root.faceScanning) {\n"
        "            root.faceRetryRequested()\n"
        "          }\n"
        "        }\n",
        "LockView.qml passwordInput.onAccepted",
    )

    # 3. Give fingerprintUnavailableNotice an id and append clickable face-auth badge
    old_notice = """    Text {
      objectName: "fingerprintUnavailableNotice"
      textFormat: Text.PlainText
      anchors.top: inputField.bottom
      anchors.topMargin: 18
      anchors.horizontalCenter: inputField.horizontalCenter
      visible: root.fingerprintConfigured && root.fingerprintUnavailable
      text: Commons.I18n.t("lock.fingerprintUnavailable")
      color: Commons.Color.lock.textError
      font.family: Style.font.family
      font.pixelSize: Style.font.heading
      font.italic: true
      horizontalAlignment: Text.AlignHCenter
    }
  }
}"""

    new_notice = """    Text {
      id: fingerprintUnavailableNotice
      objectName: "fingerprintUnavailableNotice"
      textFormat: Text.PlainText
      anchors.top: inputField.bottom
      anchors.topMargin: 18
      anchors.horizontalCenter: inputField.horizontalCenter
      visible: root.fingerprintConfigured && root.fingerprintUnavailable
      text: Commons.I18n.t("lock.fingerprintUnavailable")
      color: Commons.Color.lock.textError
      font.family: Style.font.family
      font.pixelSize: Style.font.heading
      font.italic: true
      horizontalAlignment: Text.AlignHCenter
    }

    // Active-IR face authentication pill below the field (Windows Hello UX):
    // - Hidden on fresh manual lock / idle / cancelled.
    // - Non-clickable status pill while scanning or settling after suspend resume.
    // - Clickable retry button only after failure, timeout, or unavailable.
    BorderSurface {
      id: faceBadge
      objectName: "faceAuthIndicator"
      readonly property bool retryableOutcome: root.faceOutcome === "rejected"
        || root.faceOutcome === "timeout"
        || root.faceOutcome === "unavailable"
      readonly property bool showStatus: root.faceConfigured && root.faceScanning
      readonly property bool showRetry: root.faceConfigured
        && !root.faceScanning
        && root.facePhase !== "paused"
        && retryableOutcome
      readonly property bool shown: showStatus || showRetry
      readonly property bool clickable: showRetry && root.inputEnabled
      readonly property bool isError: root.faceOutcome === "unavailable"
      readonly property string statusText: {
        if (showStatus) return faceStrings.t("face.scanning")
        if (root.faceCooldownNotice) return faceStrings.t("face.cooldown")
        if (root.faceOutcome === "rejected") return faceStrings.t("face.retry")
        if (root.faceOutcome === "timeout") return faceStrings.t("face.timeout")
        if (root.faceOutcome === "unavailable") return faceStrings.t("face.unavailable")
        return ""
      }

      visible: shown
      anchors.top: fingerprintUnavailableNotice.visible ? fingerprintUnavailableNotice.bottom : inputField.bottom
      anchors.topMargin: Style.space(14)
      anchors.horizontalCenter: inputField.horizontalCenter
      implicitWidth: faceBadgeRow.implicitWidth + Style.space(22)
      implicitHeight: faceBadgeRow.implicitHeight + Style.space(12)
      radius: Style.cornerRadius > 0 ? implicitHeight / 2 : 0
      color: Commons.Color.lock.background
      borderSpec: Border.surfaceSpec(
        "lock",
        root.faceScanning ? "border-active" : (isError ? "border-error" : "border"),
        root.faceScanning ? Commons.Color.lock.borderActive : (isError ? Commons.Color.lock.borderError : Commons.Color.lock.border),
        1,
        "border-alpha"
      )
      opacity: shown ? ((clickable && faceBadgeMouse.containsMouse) || root.faceScanning ? 1.0 : 0.84) : 0
      scale: clickable && faceBadgeMouse.pressed ? 0.97 : 1.0

      Behavior on opacity {
        NumberAnimation { duration: Style.duration(180); easing.type: Easing.OutCubic }
      }
      Behavior on scale {
        NumberAnimation {
          duration: Style.duration(160)
          easing.type: Easing.Bezier
          easing.bezierCurve: Style.easeOut
        }
      }

      Row {
        id: faceBadgeRow
        anchors.centerIn: parent
        spacing: Style.space(8)

        Text {
          textFormat: Text.PlainText
          text: root.faceScanning ? "󱗌" : "󰱻"
          color: root.faceScanning
            ? Commons.Color.accent
            : (faceBadge.isError ? Commons.Color.lock.textError : Commons.Color.lock.text)
          font.family: Style.font.family
          font.pixelSize: Style.font.icon
          anchors.verticalCenter: parent.verticalCenter
        }

        Text {
          textFormat: Text.PlainText
          text: faceBadge.statusText
          color: faceBadge.isError ? Commons.Color.lock.textError : Commons.Color.lock.text
          font.family: Style.font.family
          font.pixelSize: Style.font.body
          anchors.verticalCenter: parent.verticalCenter
        }
      }

      MouseArea {
        id: faceBadgeMouse
        anchors.fill: parent
        enabled: faceBadge.clickable
        hoverEnabled: true
        cursorShape: enabled ? Qt.PointingHandCursor : Qt.ArrowCursor
        onClicked: {
          root.faceRetryRequested()
          root.forcePasswordFocus()
        }
      }
    }
  }
}"""

    text = replace_once(text, old_notice, new_notice, "LockView.qml faceBadge")
    view_path.write_text(text, encoding="utf-8")
    return True


def patch_manifest(manifest_path: Path) -> None:
    data = json.loads(manifest_path.read_text(encoding="utf-8"))
    desc = data.get("description", "")
    if "face" not in desc.lower():
        data["description"] = (
            "Quickshell session lock with separate password, fingerprint, and active-IR face PAM flows."
        )
        manifest_path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Apply Omarchy active-IR face auth integration to a cloned lock plugin directory."
    )
    parser.add_argument("target_dir", help="Path to cloned anansi.lock plugin directory")
    args = parser.parse_args()

    target = Path(args.target_dir).resolve()
    service_qml = target / "Service.qml"
    lock_view_qml = target / "LockView.qml"
    manifest_json = target / "manifest.json"

    for required in (service_qml, lock_view_qml, manifest_json):
        if not required.is_file():
            print(f"error: missing required file: {required}", file=sys.stderr)
            return 1

    copy_assets(target)
    s_changed = patch_service_qml(service_qml)
    v_changed = patch_lock_view_qml(lock_view_qml)
    patch_manifest(manifest_json)

    print(
        f"Patched lock plugin at {target} "
        f"(Service.qml={'updated' if s_changed else 'already patched'}, "
        f"LockView.qml={'updated' if v_changed else 'already patched'})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
