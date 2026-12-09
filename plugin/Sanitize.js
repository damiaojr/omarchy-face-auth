var MAX_JSON_BYTES = 131072
var MAX_TEXT_LEN = 160
var MAX_TOOLTIP_LEN = 200
var MAX_ERROR_LEN = 160
var MAX_LABEL_LEN = 32
var MAX_ID_LEN = 64
var MAX_TIMESTAMP_LEN = 64
var MAX_TEMPLATES = 32

var SAFE_LABEL_RE = /^[A-Za-z0-9][A-Za-z0-9 _.-]{0,31}$/
var SAFE_ID_RE = /^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$/
var SAFE_TIMESTAMP_RE = /^\d{4}-\d{2}-\d{2}(?:[T ]\d{2}:\d{2}(?::\d{2}(?:\.\d{1,6})?)?(?:Z|[+-]\d{2}:?\d{2})?)?$/

function stripControlChars(value) {
  var s = value === null || value === undefined ? "" : String(value)
  // Strip C0/C1 control characters and Unicode bidirectional override controls.
  s = s.replace(/[\u0000-\u001F\u007F-\u009F\u202A-\u202E\u2066-\u2069]/g, " ")
  s = s.replace(/\s+/g, " ").trim()
  return s
}

// Neutralizes markup-significant characters (<, >, &) and control characters
// before passing dynamic text to Omarchy-owned AutoText sinks (e.g. tooltips
// or notifications). Uses safe visual homoglyphs so plain-text sinks stay clean
// while rich-text parsers cannot interpret tags or HTML entities.
function neutralizeMarkup(value, maxLen) {
  var limit = (typeof maxLen === "number" && isFinite(maxLen) && maxLen > 0)
    ? Math.floor(maxLen)
    : MAX_TEXT_LEN
  var s = stripControlChars(value)
  s = s.replace(/&/g, "\uFF06")
  s = s.replace(/</g, "\u2039")
  s = s.replace(/>/g, "\u203A")
  if (s.length > limit) {
    if (limit <= 1) return s.slice(0, limit)
    return s.slice(0, limit - 1).trimEnd() + "\u2026"
  }
  return s
}

function sanitizeId(value) {
  var s = stripControlChars(value)
  if (s.length === 0 || s.length > MAX_ID_LEN) return ""
  if (!SAFE_ID_RE.test(s)) return ""
  if (s.indexOf("..") !== -1) return ""
  return s
}

function sanitizeTimestamp(value) {
  var s = stripControlChars(value)
  if (s.length === 0 || s.length > MAX_TIMESTAMP_LEN) return ""
  if (!SAFE_TIMESTAMP_RE.test(s)) return ""
  return s
}

function parseIsoDate(value) {
  var ts = sanitizeTimestamp(value)
  if (!ts) return null
  var d = new Date(ts)
  if (isNaN(d.getTime())) return null
  return d
}

function buildLabelArg(value) {
  var s = stripControlChars(value)
  if (s.length === 0 || s.length > MAX_LABEL_LEN) {
    return { ok: false, label: "", error: "invalid_label" }
  }
  if (!SAFE_LABEL_RE.test(s)) {
    return { ok: false, label: "", error: "invalid_label" }
  }
  if (s === "." || s === "..") {
    return { ok: false, label: "", error: "invalid_label" }
  }
  return { ok: true, label: s, error: "" }
}

function clampFinite(value, minVal, maxVal, fallback) {
  var n = Number(value)
  if (!isFinite(n)) return fallback
  if (n < minVal) return minVal
  if (n > maxVal) return maxVal
  return n
}

function clampInt(value, minVal, maxVal, fallback) {
  var n = Number(value)
  if (!isFinite(n)) return fallback
  n = Math.round(n)
  if (n < minVal) return minVal
  if (n > maxVal) return maxVal
  return n
}

function scoreToPercent(score) {
  var n = Number(score)
  if (!isFinite(n)) return null
  if (n < 0) n = 0
  if (n > 1) n = 1
  return Math.round(n * 1000) / 10
}

function formatScorePercent(score, numberFormatter) {
  var pct = scoreToPercent(score)
  if (pct === null) return ""
  if (typeof numberFormatter === "function") {
    return String(numberFormatter(pct, 1)) + "%"
  }
  return pct.toFixed(1) + "%"
}

function safeParseObject(raw) {
  if (typeof raw !== "string") return null
  if (raw.length === 0 || raw.length > MAX_JSON_BYTES) return null
  var trimmed = raw.trim()
  if (trimmed.length === 0 || trimmed.charAt(0) !== "{") return null
  try {
    var parsed = JSON.parse(trimmed)
    if (!parsed || typeof parsed !== "object" || Array.isArray(parsed)) return null
    return parsed
  } catch (e) {
    return null
  }
}

function parseLastAuth(obj) {
  if (!obj || typeof obj !== "object" || Array.isArray(obj)) return null
  var result = neutralizeMarkup(obj.result || "", 40)
  var timestamp = sanitizeTimestamp(obj.timestamp || "")
  if (!result && !timestamp) return null
  var scoreVal = Number(obj.score)
  var hasScore = isFinite(scoreVal) && scoreVal >= 0
  var latencyVal = clampInt(obj.latency_ms, 0, 600000, -1)
  return {
    result: result || "unknown",
    timestamp: timestamp,
    score: hasScore ? clampFinite(scoreVal, 0, 1, 0) : null,
    latencyMs: latencyVal >= 0 ? latencyVal : null
  }
}

function deriveReadiness(status) {
  if (!status || !status.ok) return "offline"
  if (!status.cameraAvailable || !status.strobeAvailable) return "no_strobe"
  if (!status.modelsLoaded) return "no_models"
  if (!status.enabled) return "disabled"
  if (status.lidClosed) return "lid_closed"
  if (status.enrolledCount <= 0) return "unenrolled"
  return "active"
}

function parseStatusJson(raw) {
  var fallback = {
    ok: false,
    status: "daemon_unreachable",
    error: "",
    enabled: false,
    lidClosed: false,
    cameraAvailable: false,
    cameraStatus: "",
    cameraMessage: "",
    strobeAvailable: false,
    modelsLoaded: false,
    threshold: 0.5,
    enrolledCount: 0,
    user: "",
    lastAuth: null,
    readiness: "offline"
  }
  var obj = safeParseObject(raw)
  if (!obj) return fallback

  var parsed = {
    ok: obj.ok === true,
    status: neutralizeMarkup(obj.status || (obj.ok === true ? "ok" : "error"), 48),
    error: neutralizeMarkup(obj.error || "", MAX_ERROR_LEN),
    enabled: obj.enabled === true,
    lidClosed: obj.lid_closed === true,
    cameraAvailable: obj.camera_available === true,
    cameraStatus: neutralizeMarkup(obj.camera_status || "", 48),
    cameraMessage: neutralizeMarkup(obj.camera_message || "", MAX_ERROR_LEN),
    strobeAvailable: obj.strobe_available === true,
    modelsLoaded: obj.models_loaded === true,
    threshold: clampFinite(obj.threshold, 0, 1, 0.5),
    enrolledCount: clampInt(obj.enrolled_count, 0, 1000, 0),
    user: sanitizeId(obj.user || ""),
    lastAuth: parseLastAuth(obj.last_auth),
    readiness: "offline"
  }
  parsed.readiness = deriveReadiness(parsed)
  return parsed
}

function parseTemplateEntry(item) {
  if (!item || typeof item !== "object" || Array.isArray(item)) return null
  var id = sanitizeId(item.id)
  if (!id) return null
  var label = neutralizeMarkup(item.label || id, MAX_LABEL_LEN)
  if (!label) label = id
  return {
    id: id,
    label: label,
    createdAt: sanitizeTimestamp(item.created_at || ""),
    quality: clampFinite(item.quality, 0, 1, 0)
  }
}

function parseListJson(raw) {
  var fallback = {
    ok: false,
    status: "daemon_unreachable",
    error: "",
    count: 0,
    templates: [],
    lastAuth: null
  }
  var obj = safeParseObject(raw)
  if (!obj) return fallback

  var templates = []
  if (Array.isArray(obj.templates)) {
    var cap = Math.min(obj.templates.length, MAX_TEMPLATES)
    for (var i = 0; i < cap; i++) {
      var entry = parseTemplateEntry(obj.templates[i])
      if (entry) templates.push(entry)
    }
  }

  return {
    ok: obj.ok === true,
    status: neutralizeMarkup(obj.status || (obj.ok === true ? "ok" : "error"), 48),
    error: neutralizeMarkup(obj.error || "", MAX_ERROR_LEN),
    count: templates.length,
    templates: templates,
    lastAuth: parseLastAuth(obj.last_auth)
  }
}

function parseVerifyJson(raw) {
  var fallback = {
    ok: false,
    matched: false,
    status: "daemon_unreachable",
    error: "",
    label: "",
    templateId: "",
    score: null,
    threshold: 0.5,
    latencyMs: null,
    retryAfterMs: 0
  }
  var obj = safeParseObject(raw)
  if (!obj) return fallback

  var scoreNum = Number(obj.score)
  var latencyVal = clampInt(obj.latency_ms, 0, 600000, -1)

  return {
    ok: obj.ok === true,
    matched: obj.ok === true && obj.matched === true,
    status: neutralizeMarkup(obj.status || (obj.matched === true ? "matched" : "rejected"), 48),
    error: neutralizeMarkup(obj.error || "", MAX_ERROR_LEN),
    label: neutralizeMarkup(obj.label || "", MAX_LABEL_LEN),
    templateId: sanitizeId(obj.template_id || ""),
    score: isFinite(scoreNum) && scoreNum >= 0 ? clampFinite(scoreNum, 0, 1, 0) : null,
    threshold: clampFinite(obj.threshold, 0, 1, 0.5),
    latencyMs: latencyVal >= 0 ? latencyVal : null,
    retryAfterMs: clampInt(obj.retry_after_ms, 0, 600000, 0)
  }
}

function parseEnrollJson(raw) {
  var fallback = {
    ok: false,
    status: "daemon_unreachable",
    error: "",
    samplesCaptured: 0,
    latencyMs: null,
    template: null
  }
  var obj = safeParseObject(raw)
  if (!obj) return fallback

  var latencyVal = clampInt(obj.latency_ms, 0, 600000, -1)
  return {
    ok: obj.ok === true,
    status: neutralizeMarkup(obj.status || (obj.ok === true ? "enrolled" : "error"), 48),
    error: neutralizeMarkup(obj.error || "", MAX_ERROR_LEN),
    samplesCaptured: clampInt(obj.samples_captured, 0, 100, 0),
    latencyMs: latencyVal >= 0 ? latencyVal : null,
    template: parseTemplateEntry(obj.template)
  }
}

function parseDeleteJson(raw) {
  var fallback = {
    ok: false,
    status: "daemon_unreachable",
    error: "",
    id: "",
    removed: false
  }
  var obj = safeParseObject(raw)
  if (!obj) return fallback

  return {
    ok: obj.ok === true,
    status: neutralizeMarkup(obj.status || (obj.ok === true ? "deleted" : "error"), 48),
    error: neutralizeMarkup(obj.error || "", MAX_ERROR_LEN),
    id: sanitizeId(obj.id || ""),
    removed: obj.ok === true && obj.removed === true
  }
}

function parseSetEnabledJson(raw) {
  var fallback = {
    ok: false,
    status: "daemon_unreachable",
    error: "",
    enabled: false
  }
  var obj = safeParseObject(raw)
  if (!obj) return fallback

  return {
    ok: obj.ok === true,
    status: neutralizeMarkup(obj.status || (obj.ok === true ? "ok" : "error"), 48),
    error: neutralizeMarkup(obj.error || "", MAX_ERROR_LEN),
    enabled: obj.enabled === true
  }
}

if (typeof module !== "undefined") {
  module.exports = {
    MAX_JSON_BYTES: MAX_JSON_BYTES,
    MAX_TEXT_LEN: MAX_TEXT_LEN,
    MAX_TOOLTIP_LEN: MAX_TOOLTIP_LEN,
    MAX_ERROR_LEN: MAX_ERROR_LEN,
    MAX_LABEL_LEN: MAX_LABEL_LEN,
    MAX_ID_LEN: MAX_ID_LEN,
    MAX_TIMESTAMP_LEN: MAX_TIMESTAMP_LEN,
    MAX_TEMPLATES: MAX_TEMPLATES,
    stripControlChars: stripControlChars,
    neutralizeMarkup: neutralizeMarkup,
    sanitizeId: sanitizeId,
    sanitizeTimestamp: sanitizeTimestamp,
    parseIsoDate: parseIsoDate,
    buildLabelArg: buildLabelArg,
    scoreToPercent: scoreToPercent,
    formatScorePercent: formatScorePercent,
    deriveReadiness: deriveReadiness,
    parseStatusJson: parseStatusJson,
    parseListJson: parseListJson,
    parseVerifyJson: parseVerifyJson,
    parseEnrollJson: parseEnrollJson,
    parseDeleteJson: parseDeleteJson,
    parseSetEnabledJson: parseSetEnabledJson
  }
}
