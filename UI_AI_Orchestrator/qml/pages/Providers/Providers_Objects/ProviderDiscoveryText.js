.pragma library

// L1-6e (design sections 76.5 and 76.7): the fixed display text of the CLOSED tokens of the connection check and of the model browser.
// Pure functions of their arguments: no state, no I/O, no URL parsing, no rule of freshness. Every unknown token falls to a safe,
// neutral sentence - never to the token itself and never to "complete" / "not in catalog". The sentences carry no external data.

// The ONE table of the completeness banner for the panel and for the browser. "Complete" needs the exact pair complete / none.
function completenessText(kind, reason) {
    switch (String(kind) + "/" + String(reason)) {
    case "complete/none":
        return qsTr("Complete list.")
    case "incomplete/entry-cap":
        return qsTr("The list may be cut off: the entry limit was reached.")
    case "incomplete/server-signals-more":
        return qsTr("The server signals that more models exist.")
    case "incomplete/malformed-elements":
        return qsTr("Some entries of the list could not be read.")
    case "unknown/ambiguous-pagination":
        return qsTr("Completeness unknown: the paging of the server is ambiguous.")
    case "unknown/conflicting-pagination":
        return qsTr("Completeness unknown: the paging signals conflict.")
    case "unknown/profile-unrecognized":
        return qsTr("Completeness unknown: the list format is not recognised.")
    case "unknown/no-list":
        return qsTr("Completeness unknown: no list was found.")
    default:
        return qsTr("Completeness unknown.")
    }
}

// The main text of a record that is not a report (design 76.5). `error` uses the closed errorText of the C++ view instead.
function stateText(state) {
    switch (String(state)) {
    case "not_checked":
        return qsTr("Not checked yet.")
    case "checking":
        return qsTr("Checking\u2026")
    case "cancelling":
        return qsTr("Cancelling\u2026 waiting for the check to finish.")
    case "stale":
        return qsTr("Settings changed during the check; the result was discarded.")
    case "busy":
        return qsTr("Provider settings were being changed during the check; the result was discarded.")
    case "cancelled":
        return qsTr("Check cancelled.")
    case "error":
        return qsTr("The check ended with an error.")
    default:
        return ""
    }
}

// The text that replaces the list of the browser (design 76.7).
function unavailableText(reason) {
    switch (String(reason)) {
    case "not_checked":
    case "checking":
    case "cancelling":
    case "cancelled":
    case "error":
    case "stale":
    case "busy":
        return stateText(reason)
    case "no_list":
        return qsTr("The server did not publish a usable model list.")
    case "inconsistent":
        return qsTr("The list could not be shown.")
    case "replaced":
        return qsTr("The result was replaced by a newer one; reopen the list.")
    default:
        return qsTr("The list could not be shown.")
    }
}

function membershipLabel(membership, catalogEnabled) {
    switch (String(membership)) {
    case "in_catalog":
        return catalogEnabled === true ? qsTr("In catalog") : qsTr("In catalog (disabled)")
    case "not_in_catalog":
        return qsTr("Not in catalog")
    default:
        // an unread catalog is never shown as "Not in catalog"
        return qsTr("Catalog unavailable")
    }
}

function refusalText(code) {
    switch (String(code)) {
    case "provider.config_busy":
        return qsTr("Provider settings are being changed; try again.")
    case "provider.config_changed":
        return qsTr("Provider settings changed; check again.")
    case "provider.not_found":
        return qsTr("This provider no longer exists.")
    case "provider.storage_error":
        return qsTr("Provider settings could not be read.")
    case "provider.request_id_exhausted":
        return qsTr("The request counter of this session is exhausted; restart the application.")
    default:
        return qsTr("The check was not accepted.")
    }
}

// These two refusals end the possibility of a new check; every other refusal keeps the explicit Check action.
function refusalBlocksCheck(code) {
    return code === "provider.not_found" || code === "provider.request_id_exhausted"
}

// An extra line chosen by the closed errorCode (the primary sentence is the errorText of the C++ view).
function errorExtraText(code) {
    switch (String(code)) {
    case "provider.unsupported_kind":
        return qsTr("Model discovery is not available for this kind of provider.")
    default:
        return ""
    }
}

function needsKey(code) {
    return code === "credential.unavailable" || code === "credential.missing" || code === "credential.invalid"
}

function reachabilityLabel(token) {
    switch (String(token)) {
    case "unknown": return qsTr("Nothing was checked")
    case "reachable": return qsTr("The server answered")
    case "connect-failed": return qsTr("The server could not be reached")
    case "timed-out": return qsTr("The check ran out of time")
    case "name-not-resolved": return qsTr("The host name could not be resolved")
    case "tls-failed": return qsTr("The secure connection failed")
    case "redirect-not-followed": return qsTr("The server redirected the request")
    case "cancelled": return qsTr("The check was cancelled")
    case "response-too-large": return qsTr("The answer was larger than allowed")
    case "refused-by-policy": return qsTr("The address is not allowed for this check")
    case "invalid-address": return qsTr("The stored address is not valid")
    case "transport-failed": return qsTr("The request failed")
    default: return qsTr("Unknown")
    }
}

// L9-2: the ONE next-step sentence of the check report, chosen by the closed reachability token. Every other (or unknown) token has none.
function reachabilityNextStep(token) {
    switch (String(token)) {
    case "connect-failed": return qsTr("Make sure the server is running and that its port matches the address.")
    default: return ""
    }
}

function verdictLabel(token) {
    switch (String(token)) {
    case "not-checked": return qsTr("Not checked")
    case "model-list-ok": return qsTr("The server returned a model list")
    case "unauthorized": return qsTr("The credentials were refused (401)")
    case "forbidden": return qsTr("The request is forbidden (403)")
    case "route-not-found": return qsTr("No model list at this address (404)")
    case "server-error": return qsTr("The server reported an error")
    case "unexpected-status": return qsTr("Unexpected HTTP status")
    case "body-incomplete": return qsTr("The answer was cut off")
    case "not-json": return qsTr("The answer is not usable JSON")
    case "unexpected-shape": return qsTr("The answer is not a model list in the expected form")
    case "parse-limit-reached": return qsTr("The answer exceeds a local reading limit")
    default: return qsTr("Unknown")
    }
}

function httpStatusText(status) {
    return Number(status) > 0 ? String(status) : "\u2014"
}

// The permanent limits of what a model list proves (design 76.5 and 76.7).
function reportLimitText() {
    return qsTr("A model list does not show that chat, tools, Manifest Runs, context size, price or a loaded model are supported.")
}

function browserLimitText() {
    return qsTr("A discovered model name does not show that chat, tools, Manifest Runs, context size, price or a loaded model are supported.")
}
