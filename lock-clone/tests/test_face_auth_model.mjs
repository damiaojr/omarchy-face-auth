import assert from "node:assert/strict"
import { createRequire } from "node:module"
import path from "node:path"
import { fileURLToPath } from "node:url"

const __dirname = path.dirname(fileURLToPath(import.meta.url))
const require = createRequire(import.meta.url)
const Model = require(path.join(__dirname, "..", "FaceAuthModel.js"))

let passed = 0
function test(name, fn) {
  fn()
  passed += 1
  console.log(`PASS: ${name}`)
}

const READY_JSON = JSON.stringify({
  ok: true,
  enabled: true,
  camera_available: true,
  strobe_available: true,
  models_loaded: true,
  lid_closed: false,
  enrolled_count: 2
})

test("classifyProbe requires PAM + enabled + strobe + camera + models + templates (ignores transient lid_closed)", () => {
  assert.equal(Model.classifyProbe(true, READY_JSON), "ready")
  assert.equal(Model.classifyProbe(false, READY_JSON), "no")
  assert.equal(Model.classifyProbe(true, JSON.stringify({ ok: true, enabled: false, camera_available: true, strobe_available: true, models_loaded: true, enrolled_count: 1 })), "no")
  assert.equal(Model.classifyProbe(true, JSON.stringify({ ok: true, enabled: true, camera_available: true, strobe_available: false, models_loaded: true, enrolled_count: 1 })), "no")
  assert.equal(Model.classifyProbe(true, JSON.stringify({ ok: true, enabled: true, camera_available: true, strobe_available: true, models_loaded: true, enrolled_count: 0 })), "no")
  assert.equal(Model.classifyProbe(true, JSON.stringify({ ok: true, enabled: true, camera_available: true, strobe_available: true, models_loaded: true, lid_closed: true, enrolled_count: 1 })), "ready")
  assert.equal(Model.classifyProbe(true, JSON.stringify({ ok: false, status: "daemon_unreachable" })), "unknown")
  assert.equal(Model.classifyProbeJson(JSON.stringify({ ok: false, status: "missing_pam" })), "no")
})

test("fresh manual lock (Super+L) arms on wake and does NOT trigger immediate scan", () => {
  let state = Model.createInitialState(true)
  let r = Model.onLockStarted(state)
  state = r.state
  assert.equal(r.action, "none")
  assert.equal(state.phase, "waiting_for_wake")
  assert.equal(state.paused, false)

  // Mouse movement / keypress while already awake must NOT scan.
  r = Model.onWake(state, 1000, false)
  assert.equal(r.action, "none")
  assert.equal(r.state.phase, "waiting_for_wake")
})

test("blank -> wake triggers exactly one immediate scan", () => {
  let state = Model.onLockStarted(Model.createInitialState(true)).state
  let r = Model.onBlank(state, 5000)
  state = r.state
  assert.equal(state.paused, true)
  assert.equal(state.phase, "paused")
  assert.equal(r.action, "none")

  r = Model.onWake(state, 10000, false)
  state = r.state
  assert.equal(r.action, "start_now")
  assert.equal(state.phase, "scanning")
  assert.equal(state.paused, false)

  // Another wake event while awake/scanning does nothing.
  r = Model.onWake(state, 10100, false)
  assert.equal(r.action, "none")
})

test("suspend resume waits 500ms settle delay once even if wake repeats during settle", () => {
  let state = Model.onLockStarted(Model.createInitialState(true)).state
  state = Model.onBlank(state, 5000).state
  let r = Model.onSleepDetected(state, 6000)
  state = r.state
  assert.equal(state.sleptWhilePaused, true)

  // First wake (e.g. runWake after faceResumeTimer sets sleptWhilePaused) schedules settle once.
  r = Model.onWake(state, 60000, false)
  state = r.state
  assert.equal(r.action, "schedule_resume")
  assert.equal(r.delayMs, 500)
  assert.equal(state.phase, "settling_resume")
  assert.equal(state.sleptWhilePaused, false)

  // Duplicate suspend-resume notification while already settling does NOT re-schedule.
  r = Model.onWake(state, 60010, true)
  state = r.state
  assert.equal(r.action, "none")
  assert.equal(state.phase, "settling_resume")

  r = Model.onResumeSettleElapsed(state)
  state = r.state
  assert.equal(r.action, "start_now")
  assert.equal(state.phase, "scanning")
})

test("blank without observed sleep wakes immediately (no premature sleep settle)", () => {
  let state = Model.onLockStarted(Model.createInitialState(true)).state
  state = Model.onBlank(state, 5000).state
  // No onSleepDetected() called — mimics repeated lock IPC without actual suspend.
  assert.equal(state.sleptWhilePaused, false)
  const r = Model.onWake(state, 25000, false)
  assert.equal(r.action, "start_now")
  assert.equal(r.delayMs, 0)
  assert.equal(r.state.phase, "scanning")
})

test("typing password aborts active scan and never restarts automatically", () => {
  let state = Model.onLockStarted(Model.createInitialState(true)).state
  state = Model.onBlank(state, 5000).state
  state = Model.onWake(state, 10000, false).state
  assert.equal(state.phase, "scanning")

  let r = Model.onPasswordTyping(state, 10200)
  state = r.state
  assert.equal(r.action, "abort")
  assert.equal(state.phase, "completed")
  assert.equal(state.lastOutcome, "cancelled")

  // Further typing / wake events while awake do nothing.
  assert.equal(Model.onWake(state, 10300, false).action, "none")
  assert.equal(Model.onPasswordTyping(state, 10400).action, "none")
})

test("failure does NOT loop continuously and enforces 4000ms manual retry cooldown", () => {
  let state = Model.onLockStarted(Model.createInitialState(true)).state
  state = Model.onBlank(state, 5000).state
  state = Model.onWake(state, 10000, false).state

  let r = Model.onAttemptFinished(state, "rejected", 12000)
  state = r.state
  assert.equal(r.action, "none")
  assert.equal(state.phase, "completed")
  assert.equal(state.lastOutcome, "rejected")

  // Immediate click within 4000ms is blocked by cooldown.
  r = Model.onManualRetry(state, 14000)
  assert.equal(r.action, "cooldown")
  assert.equal(r.remainingMs, 2000)
  assert.equal(Model.canManualRetry(state, 14000), false)

  // Click at >= 4000ms starts exactly one scan.
  assert.equal(Model.canManualRetry(state, 16000), true)
  r = Model.onManualRetry(state, 16000)
  state = r.state
  assert.equal(r.action, "start_now")
  assert.equal(state.phase, "scanning")

  // Double-click while already scanning does nothing.
  r = Model.onManualRetry(state, 16050)
  assert.equal(r.action, "none")
})

test("match unlocks session and resets state cleanly", () => {
  let state = Model.onLockStarted(Model.createInitialState(true)).state
  state = Model.onBlank(state, 5000).state
  state = Model.onWake(state, 10000, false).state

  const r = Model.onAttemptFinished(state, "matched", 10400)
  assert.equal(r.action, "unlock")
  assert.equal(r.state.locked, false)
  assert.equal(r.state.phase, "idle")
})

test("blank during active scan immediately aborts IR scan", () => {
  let state = Model.onLockStarted(Model.createInitialState(true)).state
  state = Model.onBlank(state, 5000).state
  state = Model.onWake(state, 10000, false).state
  assert.equal(state.phase, "scanning")

  const r = Model.onBlank(state, 10500)
  assert.equal(r.action, "abort")
  assert.equal(r.state.paused, true)
  assert.equal(r.state.phase, "paused")
})

test("unavailable or unenrolled stays completely inactive on wake and manual click", () => {
  let state = Model.onLockStarted(Model.createInitialState(false)).state
  state = Model.onProbeResult(state, "no").state
  assert.equal(state.available, false)

  state = Model.onBlank(state, 5000).state
  assert.equal(Model.onWake(state, 10000, false).action, "none")
  assert.equal(Model.onWake(state, 15000, true).action, "none")
  assert.equal(Model.onManualRetry(state, 20000).action, "none")
})

test("unlock aborts any settling or scanning attempt", () => {
  let state = Model.onLockStarted(Model.createInitialState(true)).state
  state = Model.onWake(state, 20000, true).state
  assert.equal(state.phase, "settling_resume")
  const r = Model.onUnlocked(state)
  assert.equal(r.action, "abort")
  assert.equal(r.state.locked, false)
  assert.equal(r.state.phase, "idle")
})

test("lid-close lock probe (lid_closed: true) -> blank/sleep -> suspend resume schedules settle then scans", () => {
  const lidClosedJson = JSON.stringify({
    ok: true,
    enabled: true,
    camera_available: true,
    strobe_available: true,
    models_loaded: true,
    lid_closed: true,
    enrolled_count: 1
  })
  const probeStatus = Model.classifyProbe(true, lidClosedJson)
  assert.equal(probeStatus, "ready")

  let state = Model.onLockStarted(Model.createInitialState(true)).state
  state = Model.onProbeResult(state, probeStatus).state
  assert.equal(state.available, true)
  assert.equal(state.phase, "waiting_for_wake")

  state = Model.onBlank(state, 5000).state
  assert.equal(state.paused, true)
  assert.equal(state.phase, "paused")

  state = Model.onSleepDetected(state, 6000).state
  assert.equal(state.sleptWhilePaused, true)

  let r = Model.onWake(state, 3600000, true)
  state = r.state
  assert.equal(r.action, "schedule_resume")
  assert.equal(r.delayMs, 500)
  assert.equal(state.phase, "settling_resume")

  r = Model.onResumeSettleElapsed(state)
  state = r.state
  assert.equal(r.action, "start_now")
  assert.equal(state.phase, "scanning")
})

test("UX visibility: fresh manual lock hides badge completely", () => {
  let state = Model.createInitialState(true)
  assert.equal(Model.shouldShowStatus(state), false)
  assert.equal(Model.shouldShowRetryButton(state), false)

  state = Model.onLockStarted(state).state
  assert.equal(state.phase, "waiting_for_wake")
  assert.equal(state.lastOutcome, "none")
  assert.equal(Model.shouldShowStatus(state), false)
  assert.equal(Model.shouldShowRetryButton(state), false)
})

test("UX visibility: wake/settle/scanning shows non-clickable status only", () => {
  let state = Model.onLockStarted(Model.createInitialState(true)).state
  state = Model.onBlank(state, 5000).state
  assert.equal(Model.shouldShowStatus(state), false)
  assert.equal(Model.shouldShowRetryButton(state), false)

  // Suspend resume -> settling_resume shows status only, NOT retry button.
  state = Model.onSleepDetected(state, 6000).state
  state = Model.onWake(state, 60000, true).state
  assert.equal(state.phase, "settling_resume")
  assert.equal(Model.shouldShowStatus(state), true)
  assert.equal(Model.shouldShowRetryButton(state), false)

  // Scanning shows status only, NOT retry button.
  state = Model.onResumeSettleElapsed(state).state
  assert.equal(state.phase, "scanning")
  assert.equal(Model.shouldShowStatus(state), true)
  assert.equal(Model.shouldShowRetryButton(state), false)
})

test("UX visibility: rejected, timeout, and unavailable show clickable retry button", () => {
  for (const outcome of ["rejected", "timeout", "unavailable"]) {
    let state = Model.onLockStarted(Model.createInitialState(true)).state
    state = Model.onBlank(state, 5000).state
    state = Model.onWake(state, 10000, false).state
    state = Model.onAttemptFinished(state, outcome, 12000).state
    assert.equal(state.lastOutcome, outcome)
    assert.equal(Model.shouldShowStatus(state), false)
    assert.equal(Model.shouldShowRetryButton(state), true)

    // Blanking hides the retry button again.
    const blanked = Model.onBlank(state, 15000).state
    assert.equal(Model.shouldShowStatus(blanked), false)
    assert.equal(Model.shouldShowRetryButton(blanked), false)
  }
})

test("UX visibility: typing password aborts scan to cancelled and hides badge", () => {
  let state = Model.onLockStarted(Model.createInitialState(true)).state
  state = Model.onBlank(state, 5000).state
  state = Model.onWake(state, 10000, false).state
  assert.equal(Model.shouldShowStatus(state), true)

  state = Model.onPasswordTyping(state, 10200).state
  assert.equal(state.lastOutcome, "cancelled")
  assert.equal(Model.shouldShowStatus(state), false)
  assert.equal(Model.shouldShowRetryButton(state), false)
})

test("AC lid-close (<5s before blank) -> explicit lid-open wake immediately scans", () => {
  // Closing lid on AC power runs beginLock() (paused=false, phase="waiting_for_wake").
  let state = Model.onLockStarted(Model.createInitialState(true)).state
  assert.equal(state.paused, false)
  assert.equal(state.phase, "waiting_for_wake")

  // Opening lid 3s later calls omarchy-shell lock wake -> onWake(state, now, false, true).
  const r = Model.onWake(state, 3000, false, true)
  state = r.state
  assert.equal(r.action, "start_now")
  assert.equal(r.delayMs, 0)
  assert.equal(state.phase, "scanning")
  assert.equal(state.paused, false)
  assert.equal(state.sleptWhilePaused, false)
  assert.equal(state.lastOutcome, "none")
})

test("ordinary mouse wake while awake (explicitWake=false) does NOT bounce manual Super+L", () => {
  let state = Model.onLockStarted(Model.createInitialState(true)).state
  assert.equal(state.paused, false)
  assert.equal(state.phase, "waiting_for_wake")

  const r = Model.onWake(state, 1500, false, false)
  assert.equal(r.action, "none")
  assert.equal(r.delayMs, 0)
  assert.equal(r.state.phase, "waiting_for_wake")
  assert.equal(r.state.paused, false)
})

test("duplicate explicitWake=true while already scanning or settling_resume is a safe no-op", () => {
  // Case 1: already scanning
  let scanning = Model.onLockStarted(Model.createInitialState(true)).state
  scanning = Model.onWake(scanning, 3000, false, true).state
  assert.equal(scanning.phase, "scanning")

  let r = Model.onWake(scanning, 3100, false, true)
  assert.equal(r.action, "none")
  assert.equal(r.delayMs, 0)
  assert.equal(r.state.phase, "scanning")
  assert.equal(r.state.paused, false)
  assert.equal(r.state.sleptWhilePaused, false)

  // Case 2: already settling_resume
  let settling = Model.onLockStarted(Model.createInitialState(true)).state
  settling = Model.onBlank(settling, 5000).state
  settling = Model.onSleepDetected(settling, 6000).state
  settling = Model.onWake(settling, 60000, true, false).state
  assert.equal(settling.phase, "settling_resume")

  r = Model.onWake(settling, 60050, false, true)
  assert.equal(r.action, "none")
  assert.equal(r.delayMs, 0)
  assert.equal(r.state.phase, "settling_resume")
  assert.equal(r.state.paused, false)
  assert.equal(r.state.sleptWhilePaused, false)
})

test("manual trigger (empty Enter) works directly from waiting_for_wake and enforces cooldown after prior attempt", () => {
  let state = Model.onLockStarted(Model.createInitialState(true)).state
  assert.equal(state.phase, "waiting_for_wake")

  let r = Model.onManualRetry(state, 1000)
  state = r.state
  assert.equal(r.action, "start_now")
  assert.equal(state.phase, "scanning")

  state = Model.onAttemptFinished(state, "rejected", 3000).state
  assert.equal(state.phase, "completed")

  // Within 4000ms cooldown after attempt end.
  r = Model.onManualRetry(state, 5000)
  assert.equal(r.action, "cooldown")
  assert.equal(r.remainingMs, 2000)

  // After cooldown expires.
  r = Model.onManualRetry(state, 7000)
  assert.equal(r.action, "start_now")
  assert.equal(r.state.phase, "scanning")
})

console.log(`All ${passed} FaceAuthModel.js tests passed.`)
