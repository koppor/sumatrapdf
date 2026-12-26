/* Copyright 2026 the SumatraPDF project authors (see AUTHORS file).
   License: GPLv3 */

// Citation / reference hover — lifecycle and scheduling. Popup UI, async
// render, region detection, canvas wiring, and plain-text lookup live in
// sibling RefHover*.cpp files.

#include "base/Base.h"
#include "base/Http.h"
#include "base/Pixmap.h"
#include "base/UITask.h"
#include "base/Win.h"

#include "gui/UIModels.h"

#include "DocController.h"
#include "EngineBase.h"
#include "RefHover.h"

RefHoverState* RefHoverCreate(HWND hwndCanvas) {
    auto* s = new RefHoverState();
    if (!RefHoverPopupCreate(s, hwndCanvas)) {
        delete s;
        return nullptr;
    }
    RefHoverRegisterLiveState(s);
    return s;
}

// the shown strip and the engine it was hit-tested with: kept, the engine
// would hold a closed document's file open
static void RefHoverReleaseShown(RefHoverState* s) {
    FreePixmap(s->bmp);
    s->bmp = nullptr;
    if (s->hitEngine) {
        s->hitEngine->Release();
        s->hitEngine = nullptr;
    }
}

void RefHoverDestroy(RefHoverState* s) {
    if (!s) {
        return;
    }
    RefHoverUnregisterLiveState(s);
    RefHoverDropQueuedRender(s);
    if (s->hwndPopup) {
        DestroyWindow(s->hwndPopup);
        s->hwndPopup = nullptr;
    }
    RefHoverReleaseShown(s);
    str::Free(Str(s->entryText));
    s->entryText = nullptr;
    str::Free(Str(s->parserCacheKey));
    s->parserCacheKey = nullptr;
    RefHoverFreeLookupCache(s);
    delete s;
}

// delayMs: how long the cursor must hover before the popup shows
// (the CitationHoverDelay advanced setting)
void RefHoverSchedule(RefHoverState* s, HWND hwndCanvas, int delayMs, Point screenPt, int destPage, float destX,
                      float destY, float destZoom, int srcPage, RectF srcRect, Rect pageScreenRect) {
    if (!s || delayMs < 0) {
        return;
    }
    KillTimer(hwndCanvas, kRefHoverTimerID);
    KillTimer(hwndCanvas, kRefHoverHideTimerID);

    bool sameSrc = s->displayed.srcPage == srcPage && s->displayed.srcRect == srcRect;
    if (HwndIsVisible(s->hwndPopup) && s->displayed.destPageRaw == destPage && s->displayed.destX == destX &&
        s->displayed.destY == destY && sameSrc) {
        return;
    }
    s->pending.bibProbe = false;
    s->pending.screenPt = screenPt;
    s->pending.destPage = destPage;
    s->pending.destX = destX;
    s->pending.destY = destY;
    s->pending.destRegion = {};
    s->pending.destZoom = destZoom;
    s->pending.noteRef = false;
    s->pending.brokenPdfFootnote = false;
    s->pending.srcPage = srcPage;
    s->pending.srcRect = srcRect;
    s->pending.pageScreenRect = pageScreenRect;
    if (HwndIsVisible(s->hwndPopup)) {
        delayMs = 0;
    }
    SetTimer(hwndCanvas, kRefHoverTimerID, (UINT)delayMs, nullptr);
}

// Hovering plain bibliography text (no link, no citation pattern): after the
// hover delay, probe whether the cursor sits inside a bib entry and light the
// badge at its corner (RefHoverBibProbeOnTimer). No popup.
void RefHoverScheduleBibProbe(RefHoverState* s, HWND hwndCanvas, int delayMs, int srcPage, Point pagePt) {
    if (!s || delayMs < 0) {
        return;
    }
    // still inside the badged entry: keep the badge, skip the re-probe
    if (s->bibHoverPage == srcPage && s->bibHoverRect.Contains(PointF((float)pagePt.x, (float)pagePt.y))) {
        return;
    }
    s->pending.bibProbe = true;
    s->pending.destPage = srcPage;
    s->pending.destX = (float)pagePt.x;
    s->pending.destY = (float)pagePt.y;
    SetTimer(hwndCanvas, kRefHoverTimerID, (UINT)delayMs, nullptr);
}

void RefHoverClearBibHover(RefHoverState* s, HWND hwndCanvas) {
    if (!s || s->bibHoverPage <= 0) {
        return;
    }
    s->bibHoverPage = -1;
    s->bibHoverRect = {};
    InvalidateRect(hwndCanvas, nullptr, FALSE);
}

void RefHoverHide(RefHoverState* s, HWND hwndCanvas) {
    if (!s) {
        return;
    }
    KillTimer(hwndCanvas, kRefHoverTimerID);
    KillTimer(hwndCanvas, kRefHoverHideTimerID);
    s->pending.destPage = -1;
    s->renderGen++;
    RefHoverDropQueuedRender(s);
    if (s->hwndPopup && HwndIsVisible(s->hwndPopup)) {
        ShowWindow(s->hwndPopup, SW_HIDE);
        s->displayed.destPage = -1;
    }
    RefHoverReleaseShown(s);
}

static constexpr UINT kRefHoverHidePollMs = 150;
// Like RefHoverHide but deferred: cancels any pending show immediately, then
// hides the visible popup after delayMs. While the timer is pending, moving
// the cursor onto the popup (e.g. to click a DOI link inside it) keeps it
// alive. Lets the cursor cross the gap between the link and the popup without
// the popup vanishing. Cancelled by a new RefHoverSchedule / RefHoverHide.
void RefHoverScheduleHide(RefHoverState* s, HWND hwndCanvas, int delayMs) {
    if (!s) {
        return;
    }
    KillTimer(hwndCanvas, kRefHoverTimerID);
    s->pending.destPage = -1;
    s->renderGen++;
    RefHoverDropQueuedRender(s);
    if (!s->hwndPopup || !HwndIsVisible(s->hwndPopup)) {
        s->displayed.destPage = -1;
        return;
    }
    delayMs = std::max(delayMs, kRefHoverHideMinMs);
    SetTimer(hwndCanvas, kRefHoverHideTimerID, (UINT)delayMs, nullptr);
}

// Fired by kRefHoverHideTimerID: hides the popup unless the cursor is now
// over it (in which case it re-arms and keeps the popup up).
void RefHoverOnHideTimer(RefHoverState* s, HWND hwndCanvas) {
    if (!s) {
        return;
    }
    KillTimer(hwndCanvas, kRefHoverHideTimerID);
    if (!s->hwndPopup || !HwndIsVisible(s->hwndPopup)) {
        return;
    }
    POINT pt;
    if (GetCursorPos(&pt)) {
        if (HwndWindowFromPoint(Point(pt.x, pt.y)) == s->hwndPopup) {
            SetTimer(hwndCanvas, kRefHoverHideTimerID, kRefHoverHidePollMs, nullptr);
            return;
        }
    }
    ShowWindow(s->hwndPopup, SW_HIDE);
    s->displayed.destPage = -1;
}

// Open a launch link (external URL / file) hit-tested inside the popup.
void RefHoverHandlePopupClick(RefHoverState* s, IPageDestination* dest) {
    if (!s || !dest || !s->ctrl) {
        return;
    }
    // dest belongs to hitEngine, which hiding releases
    EngineBase* engine = s->hitEngine;
    if (engine) {
        engine->AddRef();
    }
    RefHoverHide(s, s->hwndCanvas);
    s->ctrl->HandleLink(dest, s->linkHandler);
    if (engine) {
        engine->Release();
    }
}

// ---- JabRef push --------------------------------------------------------
//
// Ctrl+J posts the hovered bibliography entry to the local JabRef HTTP server.
// A hover-time existence check lights the popup-corner badge (RefHoverPopup.cpp
// paints it) so the user sees at a glance which references they already have.

constexpr int kJabRefPort = 23119;

// Debug builds: a test's fake JabRef listens on $SUMATRA_JABREF_PORT.
static int JabRefPort() {
#if defined(DEBUG)
    const char* s = getenv("SUMATRA_JABREF_PORT");
    if (s) {
        return atoi(s);
    }
#endif
    return kJabRefPort;
}

// Collect the UTF-8 text of every glyph whose center falls inside `region` on
// `destPage`, in text-array (reading) order (see ExtractRegionTextTemp for the
// line-join rules). Returns a heap string (caller frees with str::Free) or
// null when the region holds no text.
static char* ExtractEntryText(EngineBase* engine, int destPage, RectF region) {
    int textLen = 0;
    Rect* coords = nullptr;
    Str textUtf8 = engine->GetTextForPage(destPage, &textLen, &coords);
    TempWStr wtext = RefHoverPageTextToWStrTemp(textUtf8);
    if (!wtext.s || textLen <= 0 || !coords) {
        return nullptr;
    }
    // Undo the display padding DetectEntryBox added: engine glyph boxes carry
    // font ascent/descent slack, so the padded crop reaches the neighbouring
    // lines and their glyph centers would leak the previous entry's tail into
    // the captured text.
    region.x += kRefHoverEntryPadPt;
    region.y += kRefHoverEntryPadPt;
    region.dx -= 2.f * kRefHoverEntryPadPt;
    region.dy -= 2.f * kRefHoverEntryPadPt;
    TempStr s = ExtractRegionTextTemp(WStr(wtext.s, textLen), coords, region);
    if (len(s) == 0) {
        return nullptr;
    }
    return str::Dup(s).s;
}

// FNV-1a 64-bit. Fast, zero-dep, more than enough collision resistance for a
// short list of citation strings. Hashes byte-wise so it's UTF-8 safe.
u64 RefHoverHashEntryText(const char* s) {
    if (!s) {
        return 0;
    }
    constexpr u64 kFnvOffset = 14695981039346656037ULL;
    constexpr u64 kFnvPrime = 1099511628211ULL;
    u64 h = kFnvOffset;
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        h ^= (u64)*p;
        h *= kFnvPrime;
    }
    return h;
}

void RefHoverMarkPushed(RefHoverState* s, const char* entryText) {
    if (!s || !entryText || !*entryText) {
        return;
    }
    u64 h = RefHoverHashEntryText(entryText);
    // Don't double-record — keeps the vec from growing on repeated re-pushes
    // of the same reference (rare but cheap to guard).
    for (int i = 0; i < s->pushedEntryHashes.len; i++) {
        if (s->pushedEntryHashes[i] == h) {
            return;
        }
    }
    VecAppend(s->pushedEntryHashes, h);
}

bool RefHoverWasPushed(RefHoverState* s, const char* entryText) {
    if (!s || !entryText || !*entryText) {
        return false;
    }
    u64 h = RefHoverHashEntryText(entryText);
    for (int i = 0; i < s->pushedEntryHashes.len; i++) {
        if (s->pushedEntryHashes[i] == h) {
            return true;
        }
    }
    return false;
}

// Crude scan for `"matches": []` (empty) vs `"matches": [{` (one or more
// entries). Full JSON parsing is overkill for one boolean and keeps this TU
// independent of JsonParser.
static bool ResponseHasMatch(const char* json) {
    if (!json) {
        return false;
    }
    const char* p = strstr(json, "\"matches\"");
    if (!p) {
        return false;
    }
    p += 9;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ':') {
        p++;
    }
    if (*p != '[') {
        return false;
    }
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
        p++;
    }
    return *p == '{';
}

// Extract a top-level JSON string field, e.g. `"parserCacheKey":"abc123"` →
// `abc123`. Caller frees with str::Free. Returns nullptr when not present or
// the value contains an escape sequence (the cache tokens are CUID2 strings
// so they never do — keeping this honest about its limits).
static char* ExtractJsonString(const char* json, const char* key) {
    if (!json || !key) {
        return nullptr;
    }
    str::Builder needle;
    needle.Append(StrL("\""));
    needle.Append(Str(key));
    needle.Append(StrL("\""));
    const char* p = strstr(json, ToStrTemp(needle).s);
    if (!p) {
        return nullptr;
    }
    p += strlen(key) + 2; // past closing "
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ':') {
        p++;
    }
    if (*p != '"') {
        return nullptr;
    }
    p++;
    const char* end = p;
    while (*end && *end != '"' && *end != '\\') {
        end++;
    }
    if (*end != '"') {
        return nullptr;
    }
    return str::Dup(Str(p, (int)(end - p))).s;
}

struct ExistenceCheckAsyncData {
    RefHoverState* s;
    int version;
    char* entryText; // owned
    HWND hwndCanvas;
    WindowTab* tab; // opaque; validated by RefHoverAddMarker on the UI thread
    int srcPage;
    RectF srcRect;
};

struct ExistenceCheckUIData {
    RefHoverState* s;
    int version;
    bool ok;              // HTTP request itself succeeded (server reachable + 2xx)
    bool exists;          // 2xx + matches array non-empty
    int httpStatus;       // 0 = TCP/WinINet failure; 4xx/5xx = server reached but errored
    char* parserCacheKey; // owned; null if not returned
    char* matchScope;     // owned: "active" / "other" / "none" (or null on parse miss)
    char* entryText;      // owned; needed to record the positive lookup in the local set
    HWND hwndCanvas;
    WindowTab* tab;
    int srcPage;
    RectF srcRect;
};

// ---- known-entries cache ----
//
// Last JabRef answer per entry-text hash, shared by hover, auto-scan and the
// per-document disk restore. Positive answers (Sent / RelatedMatch) are kept
// for the session; a NoMatch expires, so a reference added to JabRef later
// is found again without restarting.
struct KnownEntry {
    u64 hash;
    RefHoverPushStatus status;
    u64 tickMs;
};
static Vec<KnownEntry> gKnownEntries;
constexpr u64 kNoMatchTtlMs = 5 * 60 * 1000;

void RefHoverKnownAdd(u64 hash, RefHoverPushStatus status) {
    for (int i = 0; i < len(gKnownEntries); i++) {
        KnownEntry& e = gKnownEntries[i];
        if (e.hash != hash) {
            continue;
        }
        // never downgrade a positive answer
        bool positive = (e.status == RefHoverPushStatus::Sent || e.status == RefHoverPushStatus::RelatedMatch);
        if (status == RefHoverPushStatus::NoMatch && positive) {
            return;
        }
        e.status = status;
        e.tickMs = GetTickCount64();
        return;
    }
    VecAppend(gKnownEntries, KnownEntry{hash, status, GetTickCount64()});
}

RefHoverPushStatus RefHoverKnownGet(u64 hash) {
    for (int i = 0; i < len(gKnownEntries); i++) {
        KnownEntry& e = gKnownEntries[i];
        if (e.hash != hash) {
            continue;
        }
        if (e.status == RefHoverPushStatus::NoMatch && GetTickCount64() - e.tickMs > kNoMatchTtlMs) {
            return RefHoverPushStatus::None;
        }
        return e.status;
    }
    return RefHoverPushStatus::None;
}

static void ExistenceCheckUI(ExistenceCheckUIData* t) {
    // Cache the answer regardless of whether a newer hover superseded this
    // one — it is keyed by the entry's text, not the hover.
    {
        u64 hash = RefHoverHashEntryText(t->entryText);
        bool isActive = t->matchScope && str::Eq(Str(t->matchScope), StrL("active"));
        if (isActive) {
            RefHoverKnownAdd(hash, RefHoverPushStatus::Sent);
        } else if (t->exists) {
            RefHoverKnownAdd(hash, RefHoverPushStatus::RelatedMatch);
        } else if (t->ok) {
            RefHoverKnownAdd(hash, RefHoverPushStatus::NoMatch);
        }
    }
    // Stale result: a newer entry replaced ours before the check came back.
    // Silently drop so the new entry's badge / cache key isn't overwritten.
    if (t->s && t->version == t->s->entryVersion) {
        if (t->parserCacheKey) {
            str::Free(Str(t->s->parserCacheKey));
            t->s->parserCacheKey = t->parserCacheKey;
            t->parserCacheKey = nullptr; // ownership transferred to RefHoverState
        }
        bool isActiveLibMatch = t->matchScope && str::Eq(Str(t->matchScope), StrL("active"));
        if (isActiveLibMatch) {
            // Record the positive answer (active library) so a subsequent
            // flake (server 500, LLM quota, network glitch) can't flip the
            // badge back to NoMatch on the next hover of the same citation.
            // Other-library matches are *not* cached — Ctrl+J would still
            // add to the active library, so the user needs to keep seeing
            // the olive cue.
            RefHoverMarkPushed(t->s, t->entryText);
        }
        // Persist a marker dot for a confirmed library match, so entries and
        // citations the user merely hovered keep their dot (mint = active
        // library, olive = another open library).
        if ((isActiveLibMatch || t->exists) && t->srcPage > 0) {
            RefHoverPushStatus st = isActiveLibMatch ? RefHoverPushStatus::Sent : RefHoverPushStatus::RelatedMatch;
            RefHoverAddMarker(t->hwndCanvas, t->tab, t->srcPage, t->srcRect, t->entryText, st);
        }
        // Local set already promoted the badge to Sent in RefHoverOnTimer
        // for previously-confirmed citations — don't downgrade that.
        if (t->s->pushStatus != RefHoverPushStatus::Sent) {
            if (isActiveLibMatch) {
                RefHoverSetPushStatus(t->s, RefHoverPushStatus::Sent);
            } else if (t->exists) {
                // Match in some other open library — olive (related).
                RefHoverSetPushStatus(t->s, RefHoverPushStatus::RelatedMatch);
            } else if (t->ok) {
                // Server replied cleanly with empty matches → genuine no-match.
                RefHoverSetPushStatus(t->s, RefHoverPushStatus::NoMatch);
            } else if (t->httpStatus == 0) {
                // HTTP status 0 = TCP / WinINet error — no response received.
                // JabRef is not running (or server disabled) → orange
                // disconnect badge.
                RefHoverSetPushStatus(t->s, RefHoverPushStatus::Disconnected);
            }
            // Server reachable but errored (4xx/5xx) keeps the Searching
            // square up rather than claiming a NoMatch we don't actually
            // know. The next hover re-issues the lookup.
        }
    }
    str::Free(Str(t->parserCacheKey));
    str::Free(Str(t->matchScope));
    str::Free(Str(t->entryText));
    delete t;
}

// One lookup round-trip on the calling (worker) thread. The endpoint parses +
// duplicate-checks + caches in one go; the result is JSON:
// {matches:[…], parserCacheKey:"…", matchScope:"…"}. Out-strings are owned.
static bool JabRefLookup(const char* entryText, DWORD* statusOut, bool* existsOut, char** matchScopeOut,
                         char** parserCacheKeyOut) {
    str::Builder headers;
    headers.Append(StrL("Content-Type: text/plain; charset=utf-8\r\n"));
    // identifies the caller to jabsrv's trusted-callers filter (JabRef ADR-0084)
    headers.Append(StrL("X-JabRef-Connector: SumatraPDF\r\n"));
    str::Builder body;
    body.Append(Str(entryText));
    str::Builder resp;
    DWORD status = 0;
    bool ok = HttpPost(StrL("127.0.0.1"), JabRefPort(), StrL("/libraries/current/citations/lookup"), &headers, &body,
                       &resp, &status);
    char* respStr = ToStrTemp(resp).s;
    *existsOut = ok && ResponseHasMatch(respStr);
    *parserCacheKeyOut = ok ? ExtractJsonString(respStr, "parserCacheKey") : nullptr;
    *matchScopeOut = ok ? ExtractJsonString(respStr, "matchScope") : nullptr;
    *statusOut = status;
    return ok;
}

static void ExistenceCheckAsync(ExistenceCheckAsyncData* d) {
    DWORD status = 0;
    bool exists = false;
    char* matchScope = nullptr;
    char* parserCacheKey = nullptr;
    bool ok = JabRefLookup(d->entryText, &status, &exists, &matchScope, &parserCacheKey);
    // entryText ownership transfers to UI task for the local-set update.
    auto* t = new ExistenceCheckUIData{d->s,          d->version,     ok,         exists,
                                       (int)status,   parserCacheKey, matchScope, d->entryText,
                                       d->hwndCanvas, d->tab,         d->srcPage, d->srcRect};
    delete d;
    auto fn = MkFunc0<ExistenceCheckUIData>(ExistenceCheckUI, t);
    uitask::Post(fn, "RefHoverExistenceCheck");
}

static void KickoffExistenceCheck(RefHoverState* s) {
    if (!s || !s->entryText) {
        return;
    }
    auto* d = new ExistenceCheckAsyncData{s,
                                          s->entryVersion,
                                          str::Dup(Str(s->entryText)).s,
                                          s->hwndCanvas,
                                          s->tab,
                                          s->pending.srcPage,
                                          s->pending.srcRect};
    auto fn = MkFunc0<ExistenceCheckAsyncData>(ExistenceCheckAsync, d);
    RunAsync(fn, StrL("RefHoverExistenceCheck"));
}

void RefHoverCaptureEntryAndCheck(RefHoverState* s, EngineBase* engine, int destPage, RectF region, bool isBibEntry,
                                  int contPage, RectF contRegion) {
    if (!s) {
        return;
    }
    // Push-status badge tracks the currently-displayed entry, so reset on
    // every popup transition. Bumping the version token drops any in-flight
    // existence / push UI task aimed at the previous entry.
    s->pushStatus = RefHoverPushStatus::None;
    s->entryVersion++;
    // Only bibliography entries are pushable; figures / tables / landscape
    // views aren't. We only *replace* entryText when the new entry is itself
    // a bib — non-bib hovers leave the previously-captured bib alive so
    // Ctrl+J retry still works after the popup has cycled through unrelated
    // hovers (notification reading, mouse drift over TOC / figure links).
    if (isBibEntry) {
        str::Free(Str(s->entryText));
        s->entryText = ExtractEntryText(engine, destPage, region);
        // Entry wrapping onto the next page: append its tail so the pushed
        // text is the complete reference.
        if (s->entryText && contPage > destPage && contRegion.dx > 0.f && contRegion.dy > 0.f) {
            char* tail = ExtractEntryText(engine, contPage, contRegion);
            if (tail) {
                char* whole = str::Dup(fmt("%s %s", Str(s->entryText), Str(tail))).s;
                str::Free(Str(s->entryText));
                str::Free(Str(tail));
                s->entryText = whole;
            }
        }
        // New entryText invalidates the parser-cache token issued for the
        // previous one — wait for the fresh lookup to refill it.
        str::Free(Str(s->parserCacheKey));
        s->parserCacheKey = nullptr;
        // Local already-pushed check: if the user pushed this same entry
        // earlier in the session, light the badge immediately. The async
        // server lookup still fires (it refills parserCacheKey for a future
        // re-push) but the badge no longer depends on the server agreeing
        // — which it might not when the LLM parser is rate-limited.
        if (s->entryText && RefHoverWasPushed(s, s->entryText)) {
            s->pushStatus = RefHoverPushStatus::Sent;
        }
    }

    // Hover-time existence check: ask JabRef whether this entry's title is
    // already in the current library. On match the badge lights up mint, so
    // the user sees at a glance which references they have / don't have.
    // Only fired when the *current* hover is a bib — otherwise the badge
    // would mark a figure / TOC popup with the prior bib's existence state.
    if (isBibEntry && s->entryText) {
        // Show the in-flight searching square only when we don't already
        // have a definitive answer from the local pushed-set (Sent set in
        // the RefHoverWasPushed branch above).
        if (s->pushStatus != RefHoverPushStatus::Sent) {
            // Cached answer (auto-scan, earlier hover, disk restore): light
            // the badge without another server lookup. A fresh NoMatch is
            // cached too, so re-hovers don't re-run JabRef's LLM parse.
            RefHoverPushStatus known = RefHoverKnownGet(RefHoverHashEntryText(s->entryText));
            if (known != RefHoverPushStatus::None) {
                s->pushStatus = known;
                return;
            }
            s->pushStatus = RefHoverPushStatus::Searching;
        }
        KickoffExistenceCheck(s);
    }
}

// ---- bibliography auto-scan ----
//
// Pages are scanned once per session as they become visible (Canvas paint):
// every bracket-label entry gets one existence lookup, strictly sequential,
// so JabRef's LLM-parsing lookup endpoint is never hammered. Results go into
// the known-entries cache; matches get persistent marker dots on the tab.
struct BibScanItem {
    HWND hwndCanvas;
    WindowTab* tab; // opaque; validated by RefHoverAddMarker on the UI thread
    int pageNo;
    RectF rect;
    char* entryText; // owned
};
static Vec<BibScanItem*> gBibScanQueue;
static bool gBibScanBusy = false;
static u64 gBibScanPausedUntil = 0;
constexpr u64 kBibScanPauseMs = 10 * 1000;
constexpr int kMaxBibHeadsPerPage = 64;

static void BibScanNext();

struct BibScanUIData {
    BibScanItem* it;
    bool ok;
    bool exists;
    int httpStatus;
    char* matchScope; // owned
};

// How long scanning is still paused because JabRef was unreachable, 0 if not.
int RefHoverBibScanPauseLeftMs() {
    u64 now = GetTickCount64();
    return now < gBibScanPausedUntil ? (int)(gBibScanPausedUntil - now) : 0;
}

static void BibScanUI(BibScanUIData* t) {
    gBibScanBusy = false;
    BibScanItem* it = t->it;
    if (t->httpStatus == 0) {
        // JabRef unreachable: pause scanning and drop the queue; the pages
        // are scanned again after the pause
        gBibScanPausedUntil = GetTickCount64() + kBibScanPauseMs;
        RefHoverForgetScannedPage(it->tab, it->pageNo);
        for (int i = 0; i < len(gBibScanQueue); i++) {
            RefHoverForgetScannedPage(gBibScanQueue[i]->tab, gBibScanQueue[i]->pageNo);
            str::Free(Str(gBibScanQueue[i]->entryText));
            delete gBibScanQueue[i];
        }
        VecClear(gBibScanQueue);
    } else {
        u64 hash = RefHoverHashEntryText(it->entryText);
        bool isActive = t->matchScope && str::Eq(Str(t->matchScope), StrL("active"));
        if (isActive) {
            RefHoverKnownAdd(hash, RefHoverPushStatus::Sent);
            RefHoverAddMarker(it->hwndCanvas, it->tab, it->pageNo, it->rect, it->entryText, RefHoverPushStatus::Sent);
        } else if (t->exists) {
            RefHoverKnownAdd(hash, RefHoverPushStatus::RelatedMatch);
            RefHoverAddMarker(it->hwndCanvas, it->tab, it->pageNo, it->rect, it->entryText,
                              RefHoverPushStatus::RelatedMatch);
        } else if (t->ok) {
            RefHoverKnownAdd(hash, RefHoverPushStatus::NoMatch);
        }
    }
    str::Free(Str(it->entryText));
    delete it;
    str::Free(Str(t->matchScope));
    delete t;
    BibScanNext();
}

static void BibScanAsync(BibScanItem* it) {
    DWORD status = 0;
    bool exists = false;
    char* matchScope = nullptr;
    char* parserCacheKey = nullptr;
    bool ok = JabRefLookup(it->entryText, &status, &exists, &matchScope, &parserCacheKey);
    str::Free(Str(parserCacheKey));
    auto* t = new BibScanUIData{it, ok, exists, (int)status, matchScope};
    auto fn = MkFunc0<BibScanUIData>(BibScanUI, t);
    uitask::Post(fn, "RefHoverBibScan");
}

static void BibScanNext() {
    if (gBibScanBusy || len(gBibScanQueue) == 0 || GetTickCount64() < gBibScanPausedUntil) {
        return;
    }
    BibScanItem* it = VecPopAt(gBibScanQueue, 0);
    gBibScanBusy = true;
    auto fn = MkFunc0<BibScanItem>(BibScanAsync, it);
    RunAsync(fn, StrL("RefHoverBibScan"));
}

// Detect this page's bracket-label entries and queue an existence lookup for
// each not-yet-known one. False = scanning is paused (JabRef unreachable), so
// the caller should not mark the page as scanned yet.
bool RefHoverBibScanPage(HWND hwndCanvas, WindowTab* tab, EngineBase* engine, int pageNo) {
    if (GetTickCount64() < gBibScanPausedUntil) {
        return false;
    }
    RectF mediabox = engine->PageMediabox(pageNo);
    if (mediabox.dx <= 0.f || mediabox.dy <= 0.f) {
        return true;
    }

    AutoArenaSavepoint tempScope;
    Rect* coords = nullptr;
    TempWStr text = RefHoverPageTextTemp(engine, pageNo, &coords);
    Point heads[kMaxBibHeadsPerPage];
    int nHeads = FindBibEntryHeads(text, coords, heads, kMaxBibHeadsPerPage);

    for (int i = 0; i < nHeads; i++) {
        bool isBib = false;
        RectF region = DetectEntryBox(text, coords, mediabox, (float)heads[i].x, (float)heads[i].y, nullptr, &isBib);
        if (!isBib || region.dx <= 0.f || region.dy <= 0.f) {
            continue;
        }
        char* entryText = ExtractEntryText(engine, pageNo, region);
        if (!entryText) {
            continue;
        }
        u64 hash = RefHoverHashEntryText(entryText);

        RefHoverPushStatus known = RefHoverKnownGet(hash);
        if (known == RefHoverPushStatus::Sent || known == RefHoverPushStatus::RelatedMatch) {
            // known match (e.g. restored from disk for another copy of the
            // document): just make sure the dot is there
            RefHoverAddMarker(hwndCanvas, tab, pageNo, region, entryText, known);
        }
        bool queued = false;
        for (int q = 0; q < len(gBibScanQueue) && !queued; q++) {
            queued = RefHoverHashEntryText(gBibScanQueue[q]->entryText) == hash;
        }
        if (known != RefHoverPushStatus::None || queued) {
            str::Free(Str(entryText));
            continue;
        }

        auto* it = new BibScanItem{hwndCanvas, tab, pageNo, region, entryText};
        VecAppend(gBibScanQueue, it);
    }
    BibScanNext();
    return true;
}

void RefHoverSetPushStatus(RefHoverState* s, RefHoverPushStatus status) {
    if (!s) {
        return;
    }
    s->pushStatus = status;
    if (s->hwndPopup && HwndIsVisible(s->hwndPopup)) {
        InvalidateRect(s->hwndPopup, nullptr, FALSE);
    }
    // the bib-hover badge is drawn on the canvas, repaint it too
    if (s->bibHoverPage > 0 && s->hwndCanvas) {
        InvalidateRect(s->hwndCanvas, nullptr, FALSE);
    }
}

char* RefHoverDupEntryTextIfPushable(RefHoverState* s) {
    // Popup visibility is intentionally not checked: the last-hovered entry
    // stays pushable after the popup hides so Ctrl+J still works while the
    // user is reading the result notification.
    if (!s || !s->entryText) {
        return nullptr;
    }
    return str::Dup(Str(s->entryText)).s;
}

char* RefHoverDupParserCacheKey(RefHoverState* s) {
    if (!s || !s->parserCacheKey) {
        return nullptr;
    }
    return str::Dup(Str(s->parserCacheKey)).s;
}

RefHoverPushResult RefHoverPushToJabRef(const char* entryText, const char* parserCacheKey, int* outHttpStatus,
                                        char** outRespBody) {
    if (outHttpStatus) {
        *outHttpStatus = 0;
    }
    if (outRespBody) {
        *outRespBody = nullptr;
    }
    if (!entryText && !parserCacheKey) {
        return RefHoverPushResult::Failed;
    }

    // Fast path: server already has the parsed BibEntry cached from the
    // hover-time lookup. Add request is a no-body POST against the token URL.
    // 410 Gone means the token expired (TTL or eviction) — fall through to
    // the slow path. Any other status (201, 5xx, 0) is the final answer.
    if (parserCacheKey && *parserCacheKey) {
        str::Builder cacheHeaders;
        cacheHeaders.Append(StrL("Content-Length: 0\r\n"));
        cacheHeaders.Append(StrL("X-JabRef-Connector: SumatraPDF\r\n"));
        str::Builder emptyBody;
        str::Builder cacheResp;
        DWORD cacheStatus = 0;
        str::Builder url;
        url.Append(StrL("/libraries/current/citations/"));
        url.Append(Str(parserCacheKey));
        bool cacheOk =
            HttpPost(StrL("127.0.0.1"), JabRefPort(), ToStr(url), &cacheHeaders, &emptyBody, &cacheResp, &cacheStatus);
        if (cacheOk || cacheStatus != 410) {
            if (outHttpStatus) {
                *outHttpStatus = (int)cacheStatus;
            }
            if (outRespBody && len(cacheResp) > 0) {
                *outRespBody = str::Dup(ToStr(cacheResp)).s;
            }
            return cacheOk ? RefHoverPushResult::Sent : RefHoverPushResult::Failed;
        }
        // 410 Gone — token expired. Fall through to the plain-text endpoint
        // so the user's Ctrl+J still succeeds (at the cost of one more LLM
        // call) instead of failing on a stale cache token.
    }

    // Slow path: re-parse on the server. Required when no cache token exists
    // (lookup hadn't run, or hadn't returned yet) or the token expired.
    if (!entryText) {
        return RefHoverPushResult::Failed;
    }
    str::Builder headers;
    headers.Append(StrL("Content-Type: text/plain; charset=utf-8\r\n"));
    headers.Append(StrL("X-JabRef-Connector: SumatraPDF\r\n"));
    str::Builder data;
    data.Append(Str(entryText));
    DWORD status = 0;
    str::Builder resp;
    bool ok =
        HttpPost(StrL("127.0.0.1"), JabRefPort(), StrL("/libraries/current/entries"), &headers, &data, &resp, &status);
    if (outHttpStatus) {
        *outHttpStatus = (int)status;
    }
    if (outRespBody && len(resp) > 0) {
        *outRespBody = str::Dup(ToStr(resp)).s;
    }
    return ok ? RefHoverPushResult::Sent : RefHoverPushResult::Failed;
}

int RefHoverPopupWidthCap(RefHoverState* s, int minWidth) {
    POINT pt = {s->pending.screenPt.x, s->pending.screenPt.y};
    HMONITOR monitor = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) {
        return minWidth;
    }
    int monitorWidth = info.rcWork.right - info.rcWork.left;
    return std::max(monitorWidth * 95 / 100, minWidth);
}
