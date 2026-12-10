// Pure state machine for active-IR face authentication on the Omarchy lock screen.
// Policy:
// - Fresh manual lock (Super+L): armed on wake only, never scans immediately.
// - Wake from blank or explicit system wake (e.g. lid-open IPC): triggers one bounded scan immediately.
// - Resume from suspend: waits RESUME_SETTLE_MS (500ms) for IPU3/OV7251 settle,
//   then triggers one bounded scan.
// - Explicit manual click / empty Enter: triggers one bounded scan with MANUAL_RETRY_COOLDOWN_MS (4000ms) cooldown.
// - Blank / suspend / password typing / unlock: aborts any active scan immediately.
// - Never loops continuously after failure.

var RESUME_SETTLE_MS = 500
var MANUAL_RETRY_COOLDOWN_MS = 4000
var ATTEMPT_TIMEOUT_MS = 8000
var SLEEP_GAP_MS = 2000

function createInitialState(available) {
  return {
    available: !!available,
    locked: false,
    phase: "idle",
    paused: false,
    sleptWhilePaused: false,
    lastAttemptEndMs: 0,
    lastManualTriggerMs: 0,
    lastOutcome: "none"
  }
}

function cloneState(state, patch) {
  var base = state || createInitialState(false)
  var next = {
    available: !!base.available,
    locked: !!base.locked,
    phase: base.phase || "idle",
    paused: !!base.paused,
    sleptWhilePaused: !!base.sleptWhilePaused,
    lastAttemptEndMs: Number(base.lastAttemptEndMs) || 0,
    lastManualTriggerMs: Number(base.lastManualTriggerMs) || 0,
    lastOutcome: base.lastOutcome || "none"
  }
  if (patch) {
    for (var k in patch) {
      if (Object.prototype.hasOwnProperty.call(patch, k)) {
        next[k] = patch[k]
      }
    }
  }
  return next
}

function spannedSleep(elapsedMs, expectedMs) {
  return Number(elapsedMs) > Number(expectedMs) + SLEEP_GAP_MS
}

// Evaluates PAM presence + `omarchy-face-ctl status --json` output.
// Returns "ready", "no", or "unknown". Only "ready" enables lock face auth.
function classifyProbe(pamPresent, statusJsonText) {
  if (!pamPresent) return "no"
  var raw = String(statusJsonText || "").trim()
  if (raw.length === 0 || raw.length > 65536) return "unknown"
  var obj
  try {
    obj = JSON.parse(raw)
  } catch (e) {
    return "unknown"
  }
  if (!obj || typeof obj !== "object" || Array.isArray(obj)) return "unknown"
  if (obj.status === "missing_pam") return "no"
  if (obj.ok !== true) {
    if (obj.status === "daemon_unreachable") return "unknown"
    return "no"
  }
  if (obj.enabled !== true) return "no"
  if (obj.camera_available !== true) return "no"
  if (obj.strobe_available !== true) return "no"
  if (obj.models_loaded !== true) return "no"
  // lid_closed is transient (e.g. lid-close sleep lock) and already gated
  // per-attempt by /usr/bin/omarchy-hw-laptop-closed in /etc/pam.d/omarchy-lock-face
  // and by omarchy-faced itself.
  var count = Number(obj.enrolled_count)
  if (!isFinite(count) || count <= 0) return "no"
  return "ready"
}

function classifyProbeJson(statusJsonText) {
  var raw = String(statusJsonText || "").trim()
  if (raw.length === 0) return "unknown"
  var obj
  try {
    obj = JSON.parse(raw)
  } catch (e) {
    return "unknown"
  }
  if (obj && obj.status === "missing_pam") return "no"
  return classifyProbe(true, raw)
}

function cooldownRemainingMs(state, nowMs) {
  var s = state || createInitialState(false)
  var now = Number(nowMs) || 0
  var remEnd = 0
  if (s.lastAttemptEndMs > 0) {
    var sinceEnd = now - s.lastAttemptEndMs
    if (sinceEnd >= 0 && sinceEnd < MANUAL_RETRY_COOLDOWN_MS) {
      remEnd = MANUAL_RETRY_COOLDOWN_MS - sinceEnd
    }
  }
  var remTrigger = 0
  if (s.lastManualTriggerMs > 0) {
    var sinceTrigger = now - s.lastManualTriggerMs
    if (sinceTrigger >= 0 && sinceTrigger < MANUAL_RETRY_COOLDOWN_MS) {
      remTrigger = MANUAL_RETRY_COOLDOWN_MS - sinceTrigger
    }
  }
  return Math.max(remEnd, remTrigger)
}

function canManualRetry(state, nowMs) {
  var s = state || createInitialState(false)
  if (!s.locked || !s.available || s.paused) return false
  if (s.phase === "scanning" || s.phase === "settling_resume") return false
  return cooldownRemainingMs(s, nowMs) === 0
}

function shouldShowStatus(state) {
  var s = state || createInitialState(false)
  if (!s.available || !s.locked || s.paused) return false
  return s.phase === "scanning" || s.phase === "settling_resume"
}

function shouldShowRetryButton(state) {
  var s = state || createInitialState(false)
  if (!s.available || !s.locked || s.paused) return false
  if (s.phase === "scanning" || s.phase === "settling_resume") return false
  return s.lastOutcome === "rejected"
    || s.lastOutcome === "timeout"
    || s.lastOutcome === "unavailable"
}

// Fresh manual lock (Super+L): arms on wake without scanning immediately.
function onLockStarted(state) {
  var next = cloneState(state, {
    locked: true,
    paused: false,
    sleptWhilePaused: false,
    phase: state && state.available ? "waiting_for_wake" : "idle",
    lastOutcome: "none"
  })
  return { state: next, action: "none", delayMs: 0 }
}

function onProbeResult(state, probeStatus) {
  var ready = probeStatus === "ready"
  var wasActive = state && (state.phase === "scanning" || state.phase === "settling_resume")
  if (!ready) {
    var nextOff = cloneState(state, {
      available: false,
      phase: "idle",
      lastOutcome: wasActive ? "unavailable" : (state ? state.lastOutcome : "none")
    })
    return { state: nextOff, action: wasActive ? "abort" : "none", delayMs: 0 }
  }
  var nextPhase = state && state.locked
    ? (state.paused ? "paused" : (state.phase === "idle" ? "waiting_for_wake" : state.phase))
    : "idle"
  var nextOn = cloneState(state, {
    available: true,
    phase: nextPhase
  })
  return { state: nextOn, action: "none", delayMs: 0 }
}

function onBlank(state, nowMs) {
  var s = state || createInitialState(false)
  if (!s.locked) {
    return { state: cloneState(s, { paused: true }), action: "none", delayMs: 0 }
  }
  var wasActive = s.phase === "scanning" || s.phase === "settling_resume"
  var next = cloneState(s, {
    paused: true,
    phase: "paused",
    lastOutcome: wasActive ? "cancelled" : s.lastOutcome,
    lastAttemptEndMs: wasActive ? (Number(nowMs) || s.lastAttemptEndMs) : s.lastAttemptEndMs
  })
  return { state: next, action: wasActive ? "abort" : "none", delayMs: 0 }
}

function onSleepDetected(state, nowMs) {
  var s = state || createInitialState(false)
  var wasActive = s.phase === "scanning" || s.phase === "settling_resume"
  var next = cloneState(s, {
    paused: true,
    sleptWhilePaused: true,
    phase: s.locked ? "paused" : "idle",
    lastOutcome: wasActive ? "cancelled" : s.lastOutcome,
    lastAttemptEndMs: wasActive ? (Number(nowMs) || s.lastAttemptEndMs) : s.lastAttemptEndMs
  })
  return { state: next, action: wasActive ? "abort" : "none", delayMs: 0 }
}

// Wake from blank (paused=true), explicit system wake (explicitWake=true, e.g. lid-open IPC),
// or resume from suspend (fromSuspend=true or sleptWhilePaused=true).
// Ordinary input while already awake (!state.paused && !isSuspendResume && !explicitWake)
// is intentionally a no-op so mouse movement or typing never bounces a fresh Super+L or loops the IR LED.
function onWake(state, nowMs, fromSuspend, explicitWake) {
  var s = state || createInitialState(false)
  var isSuspendResume = !!fromSuspend || s.sleptWhilePaused
  if (!s.locked || !s.available) {
    return {
      state: cloneState(s, { paused: false, sleptWhilePaused: false }),
      action: "none",
      delayMs: 0
    }
  }
  if (s.phase === "scanning" || s.phase === "settling_resume") {
    return {
      state: cloneState(s, { paused: false, sleptWhilePaused: false }),
      action: "none",
      delayMs: 0
    }
  }
  if (isSuspendResume) {
    var settling = cloneState(s, {
      paused: false,
      sleptWhilePaused: false,
      phase: "settling_resume",
      lastOutcome: "none"
    })
    return { state: settling, action: "schedule_resume", delayMs: RESUME_SETTLE_MS }
  }
  if (s.paused || !!explicitWake) {
    // Wake from blank or explicit system wake (e.g. lid-open): trigger one bounded scan immediately.
    var scanning = cloneState(s, {
      paused: false,
      sleptWhilePaused: false,
      phase: "scanning",
      lastOutcome: "none"
    })
    return { state: scanning, action: "start_now", delayMs: 0 }
  }
  return { state: cloneState(s), action: "none", delayMs: 0 }
}

function onResumeSettleElapsed(state) {
  var s = state || createInitialState(false)
  if (!s.locked || !s.available || s.paused || s.phase !== "settling_resume") {
    return { state: cloneState(s), action: "none", delayMs: 0 }
  }
  var scanning = cloneState(s, {
    phase: "scanning",
    lastOutcome: "none"
  })
  return { state: scanning, action: "start_now", delayMs: 0 }
}

function onManualRetry(state, nowMs) {
  var s = state || createInitialState(false)
  var now = Number(nowMs) || 0
  if (!s.locked || !s.available || s.paused) {
    return { state: cloneState(s), action: "none", delayMs: 0, remainingMs: 0 }
  }
  if (s.phase === "scanning" || s.phase === "settling_resume") {
    return { state: cloneState(s), action: "none", delayMs: 0, remainingMs: 0 }
  }
  var rem = cooldownRemainingMs(s, now)
  if (rem > 0) {
    return { state: cloneState(s), action: "cooldown", delayMs: 0, remainingMs: rem }
  }
  var scanning = cloneState(s, {
    phase: "scanning",
    lastManualTriggerMs: now,
    lastOutcome: "none"
  })
  return { state: scanning, action: "start_now", delayMs: 0, remainingMs: 0 }
}

// Typing a password cancels any active or pending scan cleanly.
function onPasswordTyping(state, nowMs) {
  var s = state || createInitialState(false)
  var now = Number(nowMs) || 0
  if (s.phase === "scanning" || s.phase === "settling_resume") {
    var stopped = cloneState(s, {
      phase: "completed",
      lastOutcome: "cancelled",
      lastAttemptEndMs: now > 0 ? now : s.lastAttemptEndMs
    })
    return { state: stopped, action: "abort", delayMs: 0 }
  }
  return { state: cloneState(s), action: "none", delayMs: 0 }
}

// Completes a single bounded attempt. Never loops automatically on failure.
function onAttemptFinished(state, outcome, nowMs) {
  var s = state || createInitialState(false)
  var now = Number(nowMs) || 0
  if (s.phase !== "scanning") {
    return { state: cloneState(s), action: "none", delayMs: 0 }
  }
  if (outcome === "matched" && s.locked) {
    var matchedState = cloneState(s, {
      locked: false,
      paused: false,
      sleptWhilePaused: false,
      phase: "idle",
      lastOutcome: "matched",
      lastAttemptEndMs: now
    })
    return { state: matchedState, action: "unlock", delayMs: 0 }
  }
  var failedState = cloneState(s, {
    phase: s.paused ? "paused" : "completed",
    lastOutcome: outcome || "rejected",
    lastAttemptEndMs: now
  })
  return { state: failedState, action: "none", delayMs: 0 }
}

function onUnlocked(state) {
  var s = state || createInitialState(false)
  var wasActive = s.phase === "scanning" || s.phase === "settling_resume"
  var reset = cloneState(s, {
    locked: false,
    paused: false,
    sleptWhilePaused: false,
    phase: "idle",
    lastOutcome: "none"
  })
  return { state: reset, action: wasActive ? "abort" : "none", delayMs: 0 }
}

if (typeof module !== "undefined") {
  module.exports = {
    RESUME_SETTLE_MS: RESUME_SETTLE_MS,
    MANUAL_RETRY_COOLDOWN_MS: MANUAL_RETRY_COOLDOWN_MS,
    ATTEMPT_TIMEOUT_MS: ATTEMPT_TIMEOUT_MS,
    SLEEP_GAP_MS: SLEEP_GAP_MS,
    createInitialState: createInitialState,
    spannedSleep: spannedSleep,
    classifyProbe: classifyProbe,
    classifyProbeJson: classifyProbeJson,
    cooldownRemainingMs: cooldownRemainingMs,
    canManualRetry: canManualRetry,
    shouldShowStatus: shouldShowStatus,
    shouldShowRetryButton: shouldShowRetryButton,
    onLockStarted: onLockStarted,
    onProbeResult: onProbeResult,
    onBlank: onBlank,
    onSleepDetected: onSleepDetected,
    onWake: onWake,
    onResumeSettleElapsed: onResumeSettleElapsed,
    onManualRetry: onManualRetry,
    onPasswordTyping: onPasswordTyping,
    onAttemptFinished: onAttemptFinished,
    onUnlocked: onUnlocked
  }
}
