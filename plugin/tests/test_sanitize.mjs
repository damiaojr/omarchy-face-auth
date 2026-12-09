import assert from "node:assert/strict"
import { createRequire } from "node:module"
import path from "node:path"
import { fileURLToPath } from "node:url"

const __dirname = path.dirname(fileURLToPath(import.meta.url))
const require = createRequire(import.meta.url)
const Sanitize = require(path.join(__dirname, "..", "Sanitize.js"))

let passed = 0
function test(name, fn) {
  fn()
  passed += 1
  console.log(`PASS: ${name}`)
}

test("neutralizeMarkup neutralizes tracker img tags and HTML markup", () => {
  const payload = '<img src="https://example.invalid/tracker"><b>Bold</b> & <i>Alert</i>'
  const out = Sanitize.neutralizeMarkup(payload)
  assert.equal(out.includes("<"), false)
  assert.equal(out.includes(">"), false)
  assert.equal(out.includes("&"), false)
  assert.equal(out.includes("Bold"), true)
  assert.equal(out.includes("Alert"), true)
})

test("neutralizeMarkup strips C0/C1 control chars and bidi overrides", () => {
  const payload = "Hello\u0000\u0007\n\r\t\u001B[31m\u202EWorld\u007F\u009F!"
  const out = Sanitize.neutralizeMarkup(payload)
  assert.equal(/[\u0000-\u001F\u007F-\u009F\u202A-\u202E\u2066-\u2069]/.test(out), false)
  assert.equal(out, "Hello [31m World !")
})

test("neutralizeMarkup enforces max length cap with ellipsis", () => {
  const longStr = "A".repeat(300)
  const out = Sanitize.neutralizeMarkup(longStr, 20)
  assert.equal(out.length, 20)
  assert.equal(out.endsWith("\u2026"), true)
})

test("buildLabelArg validates safe labels and rejects unsafe input", () => {
  assert.deepEqual(Sanitize.buildLabelArg("Front"), { ok: true, label: "Front", error: "" })
  assert.deepEqual(Sanitize.buildLabelArg("  Low Light 2.0_a-b  "), { ok: true, label: "Low Light 2.0_a-b", error: "" })
  assert.equal(Sanitize.buildLabelArg("").ok, false)
  assert.equal(Sanitize.buildLabelArg("..").ok, false)
  assert.equal(Sanitize.buildLabelArg("A".repeat(33)).ok, false)
  assert.equal(Sanitize.buildLabelArg("<b>Front</b>").ok, false)
  assert.equal(Sanitize.buildLabelArg("Front; rm -rf /").ok, false)
  assert.equal(Sanitize.buildLabelArg("Front$(id)").ok, false)
  assert.equal(Sanitize.buildLabelArg("--socket").ok, false)
  assert.equal(Sanitize.buildLabelArg("-l").ok, false)
  assert.equal(Sanitize.buildLabelArg(".hidden").ok, false)
})

test("sanitizeId rejects path traversal, leading dashes/dots, and shell chars", () => {
  assert.equal(Sanitize.sanitizeId("tpl_1234-abcd.01"), "tpl_1234-abcd.01")
  assert.equal(Sanitize.sanitizeId("../etc/passwd"), "")
  assert.equal(Sanitize.sanitizeId("tpl;whoami"), "")
  assert.equal(Sanitize.sanitizeId("<img src=x>"), "")
  assert.equal(Sanitize.sanitizeId("--socket"), "")
  assert.equal(Sanitize.sanitizeId("-h"), "")
  assert.equal(Sanitize.sanitizeId("."), "")
})

test("formatScorePercent clamps and formats with optional localized formatter", () => {
  assert.equal(Sanitize.formatScorePercent(0.8426), "84.3%")
  assert.equal(Sanitize.formatScorePercent(1.5), "100.0%")
  assert.equal(Sanitize.formatScorePercent(-0.2), "0.0%")
  assert.equal(Sanitize.formatScorePercent("not-a-number"), "")
  const ptFmt = (v, d) => v.toFixed(d).replace(".", ",")
  assert.equal(Sanitize.formatScorePercent(0.8426, ptFmt), "84,3%")
})

test("parseStatusJson handles active, disabled, no_strobe, unenrolled, and offline states", () => {
  const active = Sanitize.parseStatusJson(JSON.stringify({
    ok: true,
    status: "ok",
    enabled: true,
    lid_closed: false,
    camera_available: true,
    camera_status: "ok",
    strobe_available: true,
    models_loaded: true,
    threshold: 0.52,
    enrolled_count: 2,
    user: "anansi",
    last_auth: { result: "matched", timestamp: "2026-12-08T23:00:00Z", score: 0.87, latency_ms: 410 }
  }))
  assert.equal(active.ok, true)
  assert.equal(active.readiness, "active")
  assert.equal(active.enrolledCount, 2)
  assert.equal(active.lastAuth.result, "matched")
  assert.equal(active.lastAuth.latencyMs, 410)

  const noStrobe = Sanitize.parseStatusJson(JSON.stringify({
    ok: true, enabled: true, camera_available: true, strobe_available: false, models_loaded: true, enrolled_count: 1
  }))
  assert.equal(noStrobe.readiness, "no_strobe")

  const disabled = Sanitize.parseStatusJson(JSON.stringify({
    ok: true, enabled: false, camera_available: true, strobe_available: true, models_loaded: true, enrolled_count: 1
  }))
  assert.equal(disabled.readiness, "disabled")

  const unenrolled = Sanitize.parseStatusJson(JSON.stringify({
    ok: true, enabled: true, camera_available: true, strobe_available: true, models_loaded: true, enrolled_count: 0
  }))
  assert.equal(unenrolled.readiness, "unenrolled")

  const offline = Sanitize.parseStatusJson("not json at all")
  assert.equal(offline.ok, false)
  assert.equal(offline.readiness, "offline")
})

test("parseListJson neutralizes markup in labels, drops invalid IDs, and caps list size", () => {
  const many = []
  for (let i = 0; i < 40; i += 1) {
    many.push({
      id: `tpl_${i}`,
      label: i === 0 ? '<img src="https://example.invalid/tracker">Front' : `Face ${i}`,
      created_at: "2026-12-08T22:15:00Z",
      quality: 0.95
    })
  }
  many.unshift({ id: "../evil", label: "Evil", created_at: "2026-12-08T22:15:00Z", quality: 0.9 })
  const res = Sanitize.parseListJson(JSON.stringify({ ok: true, templates: many }))
  assert.equal(res.ok, true)
  assert.equal(res.templates.length <= Sanitize.MAX_TEMPLATES, true)
  assert.equal(res.templates.some(t => t.id === "../evil"), false)
  const first = res.templates.find(t => t.id === "tpl_0")
  assert.ok(first)
  assert.equal(first.label.includes("<"), false)
  assert.equal(first.label.includes(">"), false)
})

test("parseVerifyJson and parseEnrollJson sanitize dynamic fields", () => {
  const v = Sanitize.parseVerifyJson(JSON.stringify({
    ok: true,
    matched: true,
    status: "matched",
    label: "<b>Front</b>",
    template_id: "tpl_1",
    score: 0.91,
    latency_ms: 355
  }))
  assert.equal(v.matched, true)
  assert.equal(v.label.includes("<"), false)
  assert.equal(v.score, 0.91)
  assert.equal(v.latencyMs, 355)

  const e = Sanitize.parseEnrollJson(JSON.stringify({
    ok: true,
    status: "enrolled",
    samples_captured: 3,
    latency_ms: 1200,
    template: { id: "tpl_2", label: "Glasses & Hat <script>", created_at: "2026-12-08T23:10:00Z", quality: 0.88 }
  }))
  assert.equal(e.ok, true)
  assert.equal(e.samplesCaptured, 3)
  assert.equal(e.template.id, "tpl_2")
  assert.equal(e.template.label.includes("<"), false)
  assert.equal(e.template.label.includes("&"), false)
})

console.log(`All ${passed} Sanitize.js tests passed.`)
