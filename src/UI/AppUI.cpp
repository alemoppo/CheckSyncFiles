#include "UI/AppUI.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <iterator>
#include <limits>
#include <string>
#include <system_error>
#include <unordered_set>
#include <unordered_map>
#include <vector>

#ifdef WIN32_LEAN_AND_MEAN
#undef WIN32_LEAN_AND_MEAN
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <powrprof.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <shlobj.h>

#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>

#include "Filesystem/PathUtil.h"
#include "Profiling/HashProfile.h"
#include "ScanController.h"
#include "Session/SessionStore.h"
#include "Sync/SyncConfirm.h"
#include "Sync/SyncExecutor.h"
#include "Sync/SyncPlan.h"
#include "UI/ListGeometry.h"
#include "UI/RowSelection.h"
#include "UI/Utf.h"

namespace bv::ui {

// Window geometry constants (constexpr: internal linkage, shared with Layout).
constexpr int kMargin = 12;
constexpr int kLabelW = 140;
constexpr int kFieldH = 28;
constexpr int kGap = 8;
constexpr int kRowH = listgeo::kRowH;
constexpr int kBrowseW = 76;

// Geometry for the whole window, shared by render() (drawing) and
// OnMouseDown() (hit-testing) so the two can never drift apart. Declared in
// AppUI.h (forward) so the AppUI::TipControlIdAt helper can name it; only
// AppUI.cpp sees the definition.
struct Layout {
    int labelX = kMargin;
    int fieldX = 0;      // field left edge
    int fieldW = 0;      // field width
    int browseX = 0;     // browse button left edge
    int browseW = kBrowseW;

    // NOTE: no y4 — the thread-selection row was removed (Auto is resolved
    // from the IO class); y5 chains directly off y3b to leave no gap.
    int y1 = 0, y2 = 0, y3 = 0, y3b = 0, y5 = 0;
    int yCkpt = 0; // Phase 4: checkpoint interval steppers (session armed)
    int yBar = 0;  // selection / group-action bar above the results list
    int y6 = 0, y7 = 0, y8 = 0, yList = 0, listBottom = 0, summaryY = 0;
    int hTrackY = 0; // 12px horizontal-scrollbar strip just below the list
    int metricsY = 0; // footer row above the counters (standby checkbox)

    SDL_FRect sourceField, destField;
    SDL_FRect sourceBrowse, destBrowse;

    SDL_FRect startBtn, snapBtn, exportBtn, caricaBtn;
    // Phase 3: "Salva progressi" checkbox (session capture arming, right of
    // AVVIA) + resume button (right of CARICA SNAP.).
    SDL_FRect saveProgChk, recoveryFolderBtn, resumeBtn;
    // Sync: global "Sincronizza tutto" A -> B (right of RIPRENDI).
    SDL_FRect syncBtn, flushBtn;
    // Multi-selection bar (above the list).
    SDL_FRect selAllBtn, selNoneBtn, selectionActionsBtn;
};

namespace {

// Results-list row geometry: fixed checkbox gutter, then status and path.
// Path/status scroll horizontally, the checkbox stays put.
constexpr int kRowCheckX = kMargin + 4;
constexpr int kRowCheckSize = 14;
constexpr int kRowCheckHitW = 24;
constexpr int kRowStatusX = kMargin + 28;
constexpr int kRowTextX = kMargin + 146;

// Right-click context menu metrics.
constexpr int kCtxRowH = 26;
constexpr int kCtxPadX = 12;
constexpr int kCtxPadY = 6;

enum class ActionEntry { File, Directory, Link, Plain };

struct ManualAction {
    const char* label;
    Status status;
    ActionEntry entry;
    sync::ManualOp op;
    bool toA = false;

    bool AppliesTo(const FileResult& row) const {
        if (row.relativePath.empty() || row.incompleteScan) return false;
        if (status == Status::SizeMismatch) {
            if (row.status != Status::SizeMismatch && row.status != Status::ContentMismatch &&
                row.status != Status::ContentMismatchPartial) return false;
        } else if (row.status != status) {
            return false;
        }
        const bool sideB = (op == sync::ManualOp::DeleteAtDst) ? !toA : toA;
        const ReparseKind kind = sideB ? row.reparseKind : row.srcReparseKind;
        if (kind != ReparseKind::None) {
            return entry == ActionEntry::Link && kind != ReparseKind::Other &&
                   kind != ReparseKind::Unknown;
        }
        const bool isDir = sideB ? row.dstIsDirectory : row.srcIsDirectory;
        return entry == ActionEntry::Plain ||
               entry == (isDir ? ActionEntry::Directory : ActionEntry::File);
    }
};

constexpr ManualAction kManualActions[] = {
    {"Copia A -> B", Status::Missing, ActionEntry::File, sync::ManualOp::CopyToDst},
    {"Crea cartella in B", Status::Missing, ActionEntry::Directory, sync::ManualOp::CreateDirDst},
    {"Crea link in B", Status::Missing, ActionEntry::Link, sync::ManualOp::CopyToDst},
    {"Copia B -> A", Status::Extra, ActionEntry::File, sync::ManualOp::CopyToDst, true},
    {"Crea link in A", Status::Extra, ActionEntry::Link, sync::ManualOp::CopyToDst, true},
    {"Elimina da B", Status::Extra, ActionEntry::File, sync::ManualOp::DeleteAtDst},
    {"Elimina cartella da B", Status::Extra, ActionEntry::Directory, sync::ManualOp::DeleteAtDst},
    {"Elimina link da B", Status::Extra, ActionEntry::Link, sync::ManualOp::DeleteAtDst},
    {"Sostituisci con A -> B", Status::SizeMismatch, ActionEntry::Plain, sync::ManualOp::ReplaceToDst},
    {"Sostituisci link con A -> B", Status::SizeMismatch, ActionEntry::Link, sync::ManualOp::ReplaceToDst},
    {"Sostituisci con B -> A", Status::SizeMismatch, ActionEntry::Plain, sync::ManualOp::ReplaceToDst, true},
    {"Sostituisci link con B -> A", Status::SizeMismatch, ActionEntry::Link, sync::ManualOp::ReplaceToDst, true},
};

bool IsVerifiableRow(const FileResult& row) {
    return !row.relativePath.empty() && !row.isDirectory;
}

// Pattern toggle geometry (shared by hit-test and draw so the hitbox always
// matches what is drawn): 90px pitch starting at kMargin + 100.
constexpr int kVerifyPatPitch = 90;
constexpr int kVerifyPatW = kVerifyPatPitch - 8;
constexpr int kVerifyPatH = 22;
inline SDL_FRect VerifyPatRect(int i, int y) {
    return SDL_FRect{static_cast<float>(kMargin + 100 + i * kVerifyPatPitch),
                     static_cast<float>(y),
                     static_cast<float>(kVerifyPatW), static_cast<float>(kVerifyPatH)};
}

// Verify-percent slider geometry (shared by draw, hit-test and drag so the
// three can never drift apart). Layout on the y3b row, after the three
// pattern toggles:
//   [Solo dimensione] [-] [=== slider 45% ===] [+] [Contenuto completo]
constexpr int kVerifyStepX0 = kMargin + 100 + 3 * kVerifyPatPitch + 16;
constexpr int kVerifyLblW = 118;
constexpr int kVerifyBtnW = 28;
constexpr int kVerifySliderW = 190;
constexpr int kVerifyThumbW = 10;
constexpr int kVerifyMinusX = kVerifyStepX0 + kVerifyLblW;
constexpr int kVerifySliderX = kVerifyMinusX + kVerifyBtnW + 8;
constexpr int kVerifyPlusX = kVerifySliderX + kVerifySliderW + 8;
constexpr int kVerifyCtlH = 22;

// Checkpoint interval ladders (Phase 4): click -/+ to cycle fixed steps
// (0 = that trigger off; both 0 = save at the end only). No text input.
constexpr uint64_t kCkptRowsLadder[] = {0, 100, 500, 1000, 2500, 5000, 10000, 25000};
constexpr size_t kCkptRowsN = sizeof(kCkptRowsLadder) / sizeof(kCkptRowsLadder[0]);
constexpr uint64_t kCkptSecsLadder[] = {0, 10, 30, 60, 120, 300};
constexpr size_t kCkptSecsN = sizeof(kCkptSecsLadder) / sizeof(kCkptSecsLadder[0]);
uint64_t StepLadder(uint64_t cur, const uint64_t* ladder, size_t n, int dir) {
    if (dir > 0) {
        for (size_t i = 0; i < n; ++i)
            if (ladder[i] > cur) return ladder[i];
        return ladder[n - 1];
    }
    for (size_t i = n; i-- > 0;)
        if (ladder[i] < cur) return ladder[i];
    return ladder[0];
}

// Checkpoint row: checkbox and two -/value/+ steppers.
constexpr int kCkptX0 = kMargin + 170;
constexpr int kCkptBtnW = 28;
constexpr int kCkptGap = 6;
constexpr int kCkptRowsValW = 88;
constexpr int kCkptRowsMinusX = kCkptX0;
constexpr int kCkptRowsValX = kCkptRowsMinusX + kCkptBtnW + kCkptGap;
constexpr int kCkptRowsPlusX = kCkptRowsValX + kCkptRowsValW + kCkptGap;
constexpr int kCkptSecsMinusX = kCkptRowsPlusX + kCkptBtnW + 32;
constexpr int kCkptSecsValW = 60;
constexpr int kCkptSecsValX = kCkptSecsMinusX + kCkptBtnW + kCkptGap;
constexpr int kCkptSecsPlusX = kCkptSecsValX + kCkptSecsValW + kCkptGap;
constexpr int kCkptHintX = kCkptSecsPlusX + kCkptBtnW + 16;
constexpr int kCkptCtlH = 22;

// Standby-after-run checkbox geometry: footer row above the counters
// (metricsY), right end. Wide enough for the box plus the label.
inline SDL_FRect StandbyRect(int winW, int y6) {
    constexpr float w = 200.0f, h = 24.0f;
    return SDL_FRect{static_cast<float>(winW - kMargin) - w, static_cast<float>(y6 + 3), w,
                     h};
}

// Slider pixel -> 0..100 percent (clamped, rounded).
int SliderPercentFromX(int mx) {
    const double frac =
        static_cast<double>(mx - kVerifySliderX) / static_cast<double>(kVerifySliderW);
    const int p = static_cast<int>(frac * 100.0 + 0.5);
    return std::clamp(p, 0, 100);
}

Layout ComputeLayout(int W, int H) {
    Layout L;
    const int titleH = 34;
    L.fieldX = kMargin + kLabelW;
    L.browseX = W - kMargin - kBrowseW;
    L.fieldW = L.browseX - L.fieldX - kGap;

    const SDL_FRect topBand{0, 0, static_cast<float>(W), static_cast<float>(titleH)};
    (void)topBand;

    L.y1 = kMargin + titleH;
    L.y2 = L.y1 + kFieldH + kGap;
    L.y3 = L.y2 + kFieldH + kGap + 8; // back-end selection row
    L.y3b = L.y3 + 30; // partial-verify pattern/percent row
    L.y5 = L.y3b + 30;
    L.yCkpt = L.y5 + 40;
    L.y6 = L.yCkpt + 28;
    L.y7 = L.y6 + 30;
    L.y8 = L.y7 + 32;
    L.yBar = L.y8 + 32; // selection/group-action bar (26px + gaps)
    L.yList = L.yBar + 30;
    L.listBottom = H - 64;
    L.hTrackY = L.listBottom + 2; // 12px strip, 2px gap to metricsY (H-48)
    L.summaryY = H - 26;
    L.metricsY = H - 48;

    L.sourceField = {static_cast<float>(L.fieldX), static_cast<float>(L.y1),
                     static_cast<float>(L.fieldW), static_cast<float>(kFieldH)};
    L.destField = {static_cast<float>(L.fieldX), static_cast<float>(L.y2),
                   static_cast<float>(L.fieldW), static_cast<float>(kFieldH)};
    L.sourceBrowse = {static_cast<float>(L.browseX), static_cast<float>(L.y1),
                      static_cast<float>(kBrowseW), static_cast<float>(kFieldH)};
    L.destBrowse = {static_cast<float>(L.browseX), static_cast<float>(L.y2),
                    static_cast<float>(kBrowseW), static_cast<float>(kFieldH)};

    L.startBtn = {static_cast<float>(kMargin), static_cast<float>(L.y5), 120.0f, 30.0f};
    L.saveProgChk = {static_cast<float>(kMargin), static_cast<float>(L.yCkpt), 160.0f,
                     static_cast<float>(kCkptCtlH)};
    L.recoveryFolderBtn = {static_cast<float>(kCkptHintX), static_cast<float>(L.yCkpt),
                           150.0f, static_cast<float>(kCkptCtlH)};
    L.snapBtn = {static_cast<float>(kMargin + 130), static_cast<float>(L.y5), 120.0f, 30.0f};
    L.exportBtn = {static_cast<float>(kMargin + 260), static_cast<float>(L.y5), 120.0f, 30.0f};
    L.caricaBtn = {static_cast<float>(kMargin + 390), static_cast<float>(L.y5), 150.0f, 30.0f};
    L.resumeBtn = {static_cast<float>(kMargin + 550), static_cast<float>(L.y5), 130.0f, 30.0f};
    L.syncBtn = {static_cast<float>(kMargin + 690), static_cast<float>(L.y5), 140.0f, 30.0f};
    L.flushBtn = {L.syncBtn.x, L.recoveryFolderBtn.y, L.syncBtn.w, L.recoveryFolderBtn.h};

    L.selAllBtn = {static_cast<float>(kMargin), static_cast<float>(L.yBar), 190.0f, 24.0f};
    L.selNoneBtn = {static_cast<float>(kMargin + 198), static_cast<float>(L.yBar), 92.0f,
                    24.0f};
    L.selectionActionsBtn = {static_cast<float>(std::max(kMargin + 298, W - kMargin - 180)),
                             static_cast<float>(L.yBar), 180.0f, 24.0f};
    return L;
}

// Off-white / dark theme colors.
struct RGBA {
    Uint8 r, g, b, a;
};
constexpr RGBA kBg{30, 30, 34, 255};
constexpr RGBA kPanel{46, 46, 52, 255};
constexpr RGBA kRowSel{52, 68, 96, 255}; // checked-row background
constexpr RGBA kField{20, 20, 24, 255};
constexpr RGBA kBorder{90, 90, 100, 255};
constexpr RGBA kCheckDisFill{54, 54, 62, 255};   // disabled checkbox: faded well
constexpr RGBA kCheckDisBorder{80, 80, 90, 255}; // dim edge, never accent
constexpr RGBA kTextHi{235, 235, 240, 255};
constexpr RGBA kTextLo{170, 170, 180, 255};
constexpr RGBA kAccent{70, 120, 220, 255};
constexpr RGBA kAccentHover{90, 140, 235, 255};
constexpr RGBA kOk{110, 200, 120, 255};
constexpr RGBA kBad{230, 90, 90, 255};
constexpr RGBA kBadHover{250, 120, 120, 255};
constexpr RGBA kWarn{240, 170, 60, 255};

void FillRect(SDL_Renderer* ren, int x, int y, int w, int h, RGBA c) {
    SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, c.a);
    const SDL_FRect r{static_cast<float>(x), static_cast<float>(y),
                      static_cast<float>(w), static_cast<float>(h)};
    SDL_RenderFillRect(ren, &r);
}

void DrawRect(SDL_Renderer* ren, int x, int y, int w, int h, RGBA c) {
    SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, c.a);
    const SDL_FRect r{static_cast<float>(x), static_cast<float>(y),
                      static_cast<float>(w), static_cast<float>(h)};
    SDL_RenderRect(ren, &r);
}

TTF_Font* OpenFont(const char* path, float size) {
    return TTF_OpenFont(path, size);
}

std::string FindFont() {
    const char* cands[] = {
        "C:/Windows/Fonts/segoeui.ttf",
        "C:/Windows/Fonts/arial.ttf",
        "C:/Windows/Fonts/tahoma.ttf",
    };
    for (const char* c : cands) {
        if (GetFileAttributesA(c) != INVALID_FILE_ATTRIBUTES) return c;
    }
    return cands[1];
}

// Cached text textures. Text is rendered once per (font, color, string) and
// reused across frames instead of being re-uploaded to the GPU every repaint.
// This is the main way to cut GPU usage of the always-on renderer.
struct CachedText {
    TTF_Font* font;
    uint32_t color;
    std::string s;
    SDL_Texture* tex;
    int w, h;
};
std::unordered_multimap<size_t, CachedText> g_textCache;

void FlushTextCache() {
    for (auto& pair : g_textCache) {
        auto& e = pair.second;
        if (e.tex) SDL_DestroyTexture(e.tex);
    }
    g_textCache.clear();
}

// Returns a cached texture for (font, text, color); the caller must NOT destroy
// it. w/h are filled with the pixel size.
SDL_Texture* TextTextureCached(SDL_Renderer* ren, TTF_Font* font, const std::string& s,
                               SDL_Color col, int& w, int& h) {
    if (s.empty() || !font) {
        w = h = 0;
        return nullptr;
    }
    const uint32_t crgba = (static_cast<uint32_t>(col.r) << 24) |
                           (static_cast<uint32_t>(col.g) << 16) |
                           (static_cast<uint32_t>(col.b) << 8) | col.a;
    const auto key = std::hash<std::string>{}(s) ^ crgba ^ std::hash<TTF_Font*>{}(font);
    const auto range = g_textCache.equal_range(key);
    for (auto it = range.first; it != range.second; ++it) {
        const auto& e = it->second;
        if (e.font == font && e.color == crgba && e.s == s) {
            w = e.w;
            h = e.h;
            return e.tex;
        }
    }

    SDL_Surface* surf = TTF_RenderText_Blended(font, s.c_str(), s.size(), col);
    if (!surf) {
        w = h = 0;
        return nullptr;
    }
    SDL_Texture* tex = SDL_CreateTextureFromSurface(ren, surf);
    w = surf->w;
    h = surf->h;
    SDL_DestroySurface(surf);
    if (!tex) {
        w = h = 0;
        return nullptr;
    }

    if (g_textCache.size() > 512) FlushTextCache(); // crude cap, rare in practice
    g_textCache.emplace(key, CachedText{font, crgba, s, tex, w, h});
    return tex;
}

// Top-left text (status/summary/title lines).
int DrawText(SDL_Renderer* ren, TTF_Font* font, const std::string& s, int x, int y, RGBA c) {
    SDL_Color col{c.r, c.g, c.b, c.a};
    int tw = 0, th = 0;
    SDL_Texture* t = TextTextureCached(ren, font, s, col, tw, th);
    if (!t) return 0;
    SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
    const SDL_FRect d{static_cast<float>(x), static_cast<float>(y),
                      static_cast<float>(tw), static_cast<float>(th)};
    SDL_RenderTexture(ren, t, nullptr, &d);
    return tw;
}

// Draws text vertically centred inside a box [yBox, yBox+boxH], left aligned at x.
void DrawTextVCenter(SDL_Renderer* ren, TTF_Font* font, const std::string& s,
                     int x, int yBox, int boxH, RGBA c) {
    SDL_Color col{c.r, c.g, c.b, c.a};
    int tw = 0, th = 0;
    SDL_Texture* t = TextTextureCached(ren, font, s, col, tw, th);
    if (!t) return;
    SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
    const int ty = yBox + (boxH - th) / 2;
    const SDL_FRect d{static_cast<float>(x), static_cast<float>(ty),
                      static_cast<float>(tw), static_cast<float>(th)};
    SDL_RenderTexture(ren, t, nullptr, &d);
}

// Draws text like DrawTextVCenter but returns the pixel width, so consecutive
// segments (e.g. directory prefix + bold file name) can be chained.
int DrawTextVCenterW(SDL_Renderer* ren, TTF_Font* font, const std::string& s,
                     int x, int yBox, int boxH, RGBA c) {
    SDL_Color col{c.r, c.g, c.b, c.a};
    int tw = 0, th = 0;
    SDL_Texture* t = TextTextureCached(ren, font, s, col, tw, th);
    if (!t) return 0;
    SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
    const int ty = yBox + (boxH - th) / 2;
    const SDL_FRect d{static_cast<float>(x), static_cast<float>(ty),
                      static_cast<float>(tw), static_cast<float>(th)};
    SDL_RenderTexture(ren, t, nullptr, &d);
    return tw;
}

// Faux-bold variant of DrawTextVCenterW: same font/size (row metrics
// unchanged), double strike with a 1px horizontal offset. Returns the width.
int DrawTextVCenterBold(SDL_Renderer* ren, TTF_Font* font, const std::string& s,
                        int x, int yBox, int boxH, RGBA c) {
    SDL_Color col{c.r, c.g, c.b, c.a};
    int tw = 0, th = 0;
    SDL_Texture* t = TextTextureCached(ren, font, s, col, tw, th);
    if (!t) return 0;
    SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
    const int ty = yBox + (boxH - th) / 2;
    for (int dx = 0; dx <= 1; ++dx) {
        const SDL_FRect d{static_cast<float>(x + dx), static_cast<float>(ty),
                          static_cast<float>(tw), static_cast<float>(th)};
        SDL_RenderTexture(ren, t, nullptr, &d);
    }
    return tw;
}

// Draws text centred both horizontally and vertically inside a box.
void DrawTextCenterIn(SDL_Renderer* ren, TTF_Font* font, const std::string& s,
                      int xBox, int yBox, int boxW, int boxH, RGBA c) {
    SDL_Color col{c.r, c.g, c.b, c.a};
    int tw = 0, th = 0;
    SDL_Texture* t = TextTextureCached(ren, font, s, col, tw, th);
    if (!t) return;
    SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
    const int tx = xBox + (boxW - tw) / 2;
    const int ty = yBox + (boxH - th) / 2;
    const SDL_FRect d{static_cast<float>(tx), static_cast<float>(ty),
                      static_cast<float>(tw), static_cast<float>(th)};
    SDL_RenderTexture(ren, t, nullptr, &d);
}

// Draws text aligned to the right edge (rightX is the right bound of the text).
void DrawTextRight(SDL_Renderer* ren, TTF_Font* font, const std::string& s, int rightX,
                   int y, RGBA c) {
    SDL_Color col{c.r, c.g, c.b, c.a};
    int tw = 0, th = 0;
    SDL_Texture* t = TextTextureCached(ren, font, s, col, tw, th);
    if (!t) return;
    SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
    const SDL_FRect d{static_cast<float>(rightX - tw), static_cast<float>(y),
                      static_cast<float>(tw), static_cast<float>(th)};
    SDL_RenderTexture(ren, t, nullptr, &d);
}

void DrawPickerButton(SDL_Renderer* ren, TTF_Font* font, const SDL_FRect& r, bool hover,
                      bool enabled) {
    FillRect(ren, static_cast<int>(r.x), static_cast<int>(r.y),
             static_cast<int>(r.w), static_cast<int>(r.h), enabled && hover ? kAccentHover : kPanel);
    DrawRect(ren, static_cast<int>(r.x), static_cast<int>(r.y),
             static_cast<int>(r.w), static_cast<int>(r.h), kBorder);
    DrawTextCenterIn(ren, font, "Sfoglia", static_cast<int>(r.x), static_cast<int>(r.y),
                     static_cast<int>(r.w), static_cast<int>(r.h), enabled ? kTextHi : kTextLo);
}

void DrawToggle(SDL_Renderer* ren, TTF_Font* font, const std::string& label,
                int x, int y, int w, int h, bool active, bool hover = false) {
    FillRect(ren, x, y, w, h,
             hover ? kAccentHover : (active ? kAccent : kPanel));
    DrawRect(ren, x, y, w, h, kBorder);
    DrawTextCenterIn(ren, font, label, x, y, w, h, kTextHi);
}

// Grayed-out toggle for controls that currently make no sense (not clickable).
// Darker fill + dimmed text, same geometry as DrawToggle.
void DrawToggleDisabled(SDL_Renderer* ren, TTF_Font* font, const std::string& label,
                        int x, int y, int w, int h) {
    FillRect(ren, x, y, w, h, kField);
    DrawRect(ren, x, y, w, h, kBorder);
    DrawTextCenterIn(ren, font, label, x, y, w, h, kTextLo);
}

// Greedy word wrap of a UTF-8 string into lines that fit maxW pixels (font
// metrics). Words longer than maxW stay on their own line (they just overflow
// the wrap budget, which never happens for the short tooltip sentences).
std::vector<std::string> WrapTextLines(TTF_Font* font, const std::string& text, int maxW) {
    std::vector<std::string> lines;
    std::string cur;
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t sp = text.find(' ', pos);
        const std::string word =
            text.substr(pos, sp == std::string::npos ? std::string::npos : sp - pos);
        pos = (sp == std::string::npos) ? text.size() : sp + 1;
        if (word.empty()) continue;
        int ww = 0, wh = 0;
        TTF_GetStringSize(font, word.c_str(), static_cast<int>(word.size()), &ww, &wh);
        if (!cur.empty()) {
            int cw = 0, ch = 0;
            TTF_GetStringSize(font, cur.c_str(), static_cast<int>(cur.size()), &cw, &ch);
            if (cw + 6 + ww > maxW) {
                lines.push_back(cur);
                cur.clear();
            } else {
                cur += " ";
            }
        }
        cur += word;
    }
    if (!cur.empty()) lines.push_back(cur);
    return lines;
}

// Hover tooltip: dark box with wrapped text near the cursor, clamped inside
// the window (flipped left/above when it would clip). Same palette as the
// context menu (kField box, kBorder edge, kTextHi text).
void DrawTooltip(SDL_Renderer* ren, TTF_Font* font, const std::string& text, int mx, int my,
                 int winW, int winH) {
    constexpr int kMaxW = 340, kPadX = 10, kPadY = 8, kLineGap = 2;
    const std::vector<std::string> lines = WrapTextLines(font, text, kMaxW);
    if (lines.empty()) return;
    int lineH = 0, maxLineW = 0;
    for (const auto& s : lines) {
        int w = 0, h = 0;
        TTF_GetStringSize(font, s.c_str(), static_cast<int>(s.size()), &w, &h);
        maxLineW = std::max(maxLineW, w);
        lineH = std::max(lineH, h);
    }
    const int boxW = maxLineW + 2 * kPadX;
    const int boxH = lines.size() * lineH + (static_cast<int>(lines.size()) - 1) * kLineGap +
                    2 * kPadY;
    int x = mx + 16, y = my + 20; // below-right of the cursor
    if (x + boxW > winW - 4) x = mx - boxW - 12; // flip to the left
    if (y + boxH > winH - 4) y = my - boxH - 12; // flip above the cursor
    x = std::clamp(x, 4, std::max(4, winW - boxW - 4));
    y = std::clamp(y, 4, std::max(4, winH - boxH - 4));
    FillRect(ren, x, y, boxW, boxH, kField);
    DrawRect(ren, x, y, boxW, boxH, kBorder);
    int ty = y + kPadY;
    for (const auto& s : lines) {
        DrawText(ren, font, s, x + kPadX, ty, kTextHi);
        int w = 0, h = 0;
        TTF_GetStringSize(font, s.c_str(), static_cast<int>(s.size()), &w, &h);
        ty += h + kLineGap;
    }
}

// Removes the single UTF-16 codepoint immediately before `caret` (handling
// surrogate pairs), and moves the caret to just after the removed text.
void RemoveCodepointBefore(std::wstring& s, size_t& caret) {
    if (caret == 0) return;
    const size_t p = caret - 1;
    if (p > 0 && s[p] >= 0xDC00 && s[p] <= 0xDFFF &&
        s[p - 1] >= 0xD800 && s[p - 1] <= 0xDBFF) {
        s.erase(p - 1, 2);
        caret -= 2;
    } else {
        s.erase(p, 1);
        caret -= 1;
    }
}

// Removes the single UTF-16 codepoint at `caret` (handling surrogate pairs).
void RemoveCodepointAt(std::wstring& s, size_t caret) {
    if (caret >= s.size()) return;
    if (caret + 1 < s.size() && s[caret] >= 0xD800 && s[caret] <= 0xDBFF &&
        s[caret + 1] >= 0xDC00 && s[caret + 1] <= 0xDFFF) {
        s.erase(caret, 2);
    } else {
        s.erase(caret, 1);
    }
}

// Caret position stepped one codepoint left/right (never lands inside a
// surrogate pair).
size_t PrevCodepoint(const std::wstring& s, size_t caret) {
    if (caret == 0) return 0;
    const size_t p = caret - 1;
    if (p > 0 && s[p] >= 0xDC00 && s[p] <= 0xDFFF &&
        s[p - 1] >= 0xD800 && s[p - 1] <= 0xDBFF) return p - 1;
    return p;
}

size_t NextCodepoint(const std::wstring& s, size_t caret) {
    if (caret >= s.size()) return s.size();
    if (caret + 1 < s.size() && s[caret] >= 0xD800 && s[caret] <= 0xDBFF &&
        s[caret + 1] >= 0xDC00 && s[caret + 1] <= 0xDFFF) return caret + 2;
    return caret + 1;
}

// Word character for double-click selection in path fields: letters, digits
// and filename-friendly punctuation. Separators (backslash, slash, colon,
// space, quotes) break words, so a double-click selects one path component.
bool IsSelWordChar(wchar_t c) {
    if (c >= 0xD800 && c <= 0xDFFF) return false; // never split a surrogate pair
    if (c >= 0x80) return true;
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           c == L'_' || c == L'.' || c == L'-' || c == L'~';
}

// Classic double-click word selection around pos (codepoint-snapped).
void SelectWord(const std::wstring& s, size_t pos, size_t& anchor, size_t& caret) {
    pos = std::min(pos, s.size());
    if (pos > 0 && pos < s.size() && s[pos] >= 0xDC00 && s[pos] <= 0xDFFF &&
        s[pos - 1] >= 0xD800 && s[pos - 1] <= 0xDBFF) --pos;
    size_t lo = pos;
    while (lo > 0) {
        const size_t p = PrevCodepoint(s, lo);
        if (!IsSelWordChar(s[p])) break;
        lo = p;
    }
    size_t hi = pos;
    while (hi < s.size()) {
        if (!IsSelWordChar(s[hi])) break;
        hi = NextCodepoint(s, hi);
    }
    anchor = lo;
    caret = hi;
}

// Horizontal pixel offset of a caret at `caret` inside `text`, relative to the
// left edge of the field's text area (textLeft is where the glyphs begin).
int CaretPixelX(TTF_Font* font, const std::wstring& text, size_t caret,
                int textLeft) {
    int w = 0, h = 0;
    const std::string utf = ToUtf8(text.substr(0, caret));
    TTF_GetStringSize(font, utf.c_str(), utf.size(), &w, &h);
    return textLeft + w;
}

// Inverse of CaretPixelX: turns a mouse x into the nearest caret index (in
// UTF-16 code units). Positions inside a surrogate pair snap to its start.
size_t CaretFromPixelX(TTF_Font* font, const std::wstring& text, int x,
                       int textLeft) {
    if (x <= textLeft) return 0;
    size_t best = text.size();
    for (size_t i = 0; i <= text.size(); ++i) {
        if (i > 0 && i < text.size() && text[i] >= 0xDC00 && text[i] <= 0xDFFF &&
            text[i - 1] >= 0xD800 && text[i - 1] <= 0xDBFF) continue; // mid-pair
        int w = 0, h = 0;
        const std::string utf = ToUtf8(text.substr(0, i));
        TTF_GetStringSize(font, utf.c_str(), utf.size(), &w, &h);
        if (textLeft + w >= x) {
            best = i;
            break;
        }
    }
    return best;
}

// Untruncated row text, exactly as DrawResultsList draws it (status column
// excluded): directory part + file name + optional error tail.
void RowHeadTail(const FileResult& p, std::wstring& head, std::wstring& tail) {
    head = (p.isDirectory ? L"[dir] " : L"") +
           (p.fullPath.empty() ? p.relativePath : p.fullPath);
    tail.clear();
    if (!p.errorMessage.empty()) {
        tail = L"  (" + p.errorMessage + L")";
    }
}

// Pixel width of the row text: dir part in the body font, file name in bold.
int MeasureRowText(TTF_Font* body, TTF_Font* bold, const std::wstring& head,
                   const std::wstring& tail) {
    if (!body) return 0;
    if (!bold) bold = body;
    const size_t sep = head.find_last_of(L"\\/");
    const std::string dirU8 =
        ToUtf8(sep == std::wstring::npos ? std::wstring() : head.substr(0, sep + 1));
    const std::string nameU8 =
        ToUtf8(sep == std::wstring::npos ? head : head.substr(sep + 1));
    const std::string tailU8 = ToUtf8(tail);
    int w = 0, h = 0, tw = 0;
    TTF_GetStringSize(body, dirU8.c_str(), dirU8.size(), &tw, &h);
    w += tw;
    TTF_GetStringSize(bold, nameU8.c_str(), nameU8.size(), &tw, &h);
    w += tw;
    TTF_GetStringSize(body, tailU8.c_str(), tailU8.size(), &tw, &h);
    w += tw;
    return w;
}

std::string Group(std::uint64_t v) {
    std::string s = std::to_string(v);
    std::string out;
    int count = 0;
    for (auto it = s.rbegin(); it != s.rend(); ++it) {
        if (count == 3) {
            out.push_back('.');
            count = 0;
        }
        out.push_back(*it);
        ++count;
    }
    std::reverse(out.begin(), out.end());
    return out;
}

std::wstring FormatRateW(uint64_t bytes, double seconds) {
    if (seconds <= 0.0) return L"n/d";
    double v = static_cast<double>(bytes) / seconds;
    const wchar_t* units[] = {L"B/s", L"KB/s", L"MB/s", L"GB/s", L"TB/s"};
    int u = 0;
    while (v >= 1024.0 && u < 4) {
        v /= 1024.0;
        ++u;
    }
    wchar_t buf[64];
    swprintf(buf, 64, L"%.2f %ls", v, units[u]);
    return buf;
}

std::wstring FormatHms(double seconds) {
    long long total = static_cast<long long>(seconds < 0.0 ? 0.0 : seconds);
    const long long h = total / 3600;
    total %= 3600;
    const long long m = total / 60;
    total %= 60;
    wchar_t buf[32];
    swprintf(buf, 32, L"%02lld:%02lld:%02lld", h, m, total);
    return buf;
}

// Per-directory seconds with millisecond resolution ("1.234 s"), for the
// Tempistiche view. Matches the CLI FmtSec granularity.
std::wstring FormatSecW(double seconds) {
    if (seconds < 0.0) seconds = 0.0;
    wchar_t buf[32];
    swprintf(buf, 32, L"%.3f s", seconds);
    return buf;
}

// Tempistiche view: A/B side selector geometry (shared by draw + hit-test).
constexpr int kTimingSideW = 64;
constexpr int kTimingSideH = 26;
constexpr int kTimingSideGap = 8;
constexpr int kTimingLineH = 20;

// Dynamic bar scale: smallest "nice" value >= v on the 1/2/2.5/5/10 ladder
// (37->50, 480->500, 1000->1000, 1200->2000, 23000->25000, 870000->1000000),
// so small counts stay readable without tracking every fluctuation. The GUI
// feeds it the run peaks (monotonic), hence the scale only ever ratchets up.
uint64_t NiceCeil(uint64_t v) {
    if (v == 0) return 10;
    uint64_t d = 1;
    while (d <= v / 10) d *= 10; // largest 10^k <= v (v realistic: no overflow)
    if (d > (std::numeric_limits<uint64_t>::max)() / 100) {
        return (std::numeric_limits<uint64_t>::max)();
    }
    for (uint64_t m : {10ull, 20ull, 25ull, 50ull, 100ull}) {
        const uint64_t c = d * m / 10;
        if (c >= v) return c;
    }
    return d * 10; // unreachable (m = 100 always covers v < 10*d)
}

std::wstring FormatRateCountW(uint64_t count, double seconds) {
    if (seconds <= 0.0 || count == 0) return L"n/d";
    double v = static_cast<double>(count) / seconds;
    const wchar_t* units[] = {L"voci/s", L"k voci/s", L"M voci/s", L"G voci/s"};
    int u = 0;
    while (v >= 1000.0 && u < 3) {
        v /= 1000.0;
        ++u;
    }
    wchar_t buf[64];
    swprintf(buf, 64, L"%.1f %ls", v, units[u]);
    return buf;
}

const wchar_t* VerifyPatternName(bv::PartialPattern p) {
    switch (p) {
        case bv::PartialPattern::Edges: return L"Edges";
        case bv::PartialPattern::Center: return L"Center";
        case bv::PartialPattern::Random: return L"Random";
    }
    return L"?";
}

const wchar_t* StatusName(bv::Status st) {
    switch (st) {
        case bv::Status::Identical: return L"IDENTICO";
        case bv::Status::Missing: return L"MANCANTE";
        case bv::Status::Extra: return L"EXTRA";
        case bv::Status::SizeMismatch: return L"DIM_DIVERSA";
        case bv::Status::ContentMismatch: return L"CONTENUTO_DIVERSO";
        case bv::Status::IdenticalPartial: return L"IDENTICO_PARZIALE";
        case bv::Status::ContentMismatchPartial: return L"CONTENUTO_DIVERSO_PARZIALE";
        case bv::Status::ReadError: return L"ERRORE_LETTURA";
        case bv::Status::AccessDenied: return L"ACCESSO_NEGATO";
        case bv::Status::ChangedDuringScan: return L"MODIFICATO_DURANTE_SCAN";
    }
    return L"?";
}

RGBA StatusColor(bv::Status st) {
    switch (st) {
        case bv::Status::Identical:
        case bv::Status::IdenticalPartial: return kOk; // no difference found
        case bv::Status::Missing:
        case bv::Status::ContentMismatch:
        case bv::Status::ContentMismatchPartial:
        case bv::Status::AccessDenied: return kBad;
        case bv::Status::Extra:
        case bv::Status::SizeMismatch:
        case bv::Status::ChangedDuringScan: return kWarn;
        default: return kTextLo;
    }
}

// Modal folder-picker using the modern Windows IFileOpenDialog (COM).
constexpr wchar_t kRecoverySettings[] = L"Software\\CheckSyncFiles";
constexpr wchar_t kRecoveryFolderValue[] = L"RecoveryFolder";

std::wstring DefaultRecoveryFolder() {
    PWSTR local = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) {
        std::wstring path = (std::filesystem::path(local) / L"CheckSyncFiles" / L"tmp").wstring();
        CoTaskMemFree(local);
        return path;
    }
    std::error_code ec;
    const auto temp = std::filesystem::temp_directory_path(ec);
    return ec ? std::wstring{} : (temp / L"CheckSyncFiles" / L"tmp").wstring();
}

std::wstring LoadRecoveryFolder(const std::wstring& fallback) {
    DWORD bytes = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, kRecoverySettings, kRecoveryFolderValue,
                     RRF_RT_REG_SZ, nullptr, nullptr, &bytes) != ERROR_SUCCESS ||
        bytes <= sizeof(wchar_t)) {
        return fallback;
    }
    std::wstring folder(bytes / sizeof(wchar_t), L'\0');
    if (RegGetValueW(HKEY_CURRENT_USER, kRecoverySettings, kRecoveryFolderValue,
                     RRF_RT_REG_SZ, nullptr, folder.data(), &bytes) != ERROR_SUCCESS) {
        return fallback;
    }
    folder.resize(wcslen(folder.c_str()));
    return folder.empty() ? fallback : folder;
}

bool BrowseFolder(std::wstring& out) {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) return false;

    bool ok = false;
    IFileOpenDialog* pfd = nullptr;
    const CLSID clsid = CLSID_FileOpenDialog;
    hr = CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog,
                          reinterpret_cast<void**>(&pfd));
    if (SUCCEEDED(hr)) {
        DWORD opts = 0;
        pfd->GetOptions(&opts);
        pfd->SetOptions(opts | FOS_PICKFOLDERS | FOS_PATHMUSTEXIST | FOS_FORCEFILESYSTEM);
        if (SUCCEEDED(pfd->Show(nullptr))) {
            IShellItem* psi = nullptr;
            if (SUCCEEDED(pfd->GetResult(&psi))) {
                PWSTR path = nullptr;
                if (SUCCEEDED(psi->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                    out = path;
                    CoTaskMemFree(path);
                    ok = true;
                }
                psi->Release();
            }
        }
        pfd->Release();
    }
    CoUninitialize();
    return ok;
}

// Modal save-file dialog using the modern Windows IFileSaveDialog (COM).
bool BrowseSaveFile(std::wstring& out, const wchar_t* defName, bool sessionFile = false) {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) return false;

    bool ok = false;
    IFileSaveDialog* pfd = nullptr;
    hr = CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER,
                          IID_IFileSaveDialog, reinterpret_cast<void**>(&pfd));
    if (SUCCEEDED(hr)) {
        if (sessionFile) {
            const COMDLG_FILTERSPEC filter{L"Sessione BVSS (*.bvss)", L"*.bvss"};
            pfd->SetFileTypes(1, &filter);
            pfd->SetDefaultExtension(L"bvss");
            DWORD options = 0;
            if (SUCCEEDED(pfd->GetOptions(&options)))
                pfd->SetOptions(options & ~FOS_OVERWRITEPROMPT);
        }
        pfd->SetFileName(defName);
        if (SUCCEEDED(pfd->Show(nullptr))) {
            IShellItem* psi = nullptr;
            if (SUCCEEDED(pfd->GetResult(&psi))) {
                PWSTR path = nullptr;
                if (SUCCEEDED(psi->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                    out = path;
                    CoTaskMemFree(path);
                    ok = true;
                }
                psi->Release();
            }
        }
        pfd->Release();
    }
    CoUninitialize();
    return ok;
}

// Modal open-file dialog (modern Windows IFileOpenDialog, COM).
bool BrowseOpenFile(std::wstring& out, const wchar_t* filterName, const wchar_t* filterSpec,
                    const std::wstring& initialFolder = {}) {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) return false;

    bool ok = false;
    IFileOpenDialog* pfd = nullptr;
    hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                          IID_IFileOpenDialog, reinterpret_cast<void**>(&pfd));
    if (SUCCEEDED(hr)) {
        DWORD opts = 0;
        pfd->GetOptions(&opts);
        pfd->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST);
        COMDLG_FILTERSPEC filter{filterName, filterSpec};
        pfd->SetFileTypes(1, &filter);
        IShellItem* folder = nullptr;
        if (!initialFolder.empty() &&
            SUCCEEDED(SHCreateItemFromParsingName(initialFolder.c_str(), nullptr,
                                                  IID_PPV_ARGS(&folder)))) {
            pfd->SetDefaultFolder(folder);
            folder->Release();
        }
        if (SUCCEEDED(pfd->Show(nullptr))) {
            IShellItem* psi = nullptr;
            if (SUCCEEDED(pfd->GetResult(&psi))) {
                PWSTR path = nullptr;
                if (SUCCEEDED(psi->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                    out = path;
                    CoTaskMemFree(path);
                    ok = true;
                }
                psi->Release();
            }
        }
        pfd->Release();
    }
    CoUninitialize();
    return ok;
}

// Last path component (for showing a selected snapshot compactly).
std::wstring BaseName(const std::wstring& p) {
    const size_t pos = p.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? p : p.substr(pos + 1);
}

// A target usable as `explorer.exe /select,"<path>"`. An embedded `"` would
// break out of the argument quoting, and such a path can arrive from a
// hand-edited snapshot (`relativePath` is deserialized without character
// validation; live filesystems never contain `"` in names). Refuse it here:
// never offer the action and never execute it, without transforming the path.
bool IsExplorerSafePath(const std::wstring& path) {
    return !path.empty() && path.find(L'"') == std::wstring::npos;
}

} // namespace

int AppUI::run() {
    if (!init()) return 1;

    // The orchestrator notifies us on progress; the flag triggers a repaint.
    orch_.setProgressCallback([this] { dirty_.store(true); });

    const auto windowVisible = [this] {
        constexpr auto notVisible = SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN | SDL_WINDOW_OCCLUDED;
        return (SDL_GetWindowFlags(window_) & notVisible) == 0;
    };
    bool wasVisible = false;
    while (!quit_) {
        processEvents();
        if (quit_) break;

        // Consume pending updates before reading the snapshot so notifications
        // arriving during this iteration still wake the next one.
        const bool changed = dirty_.exchange(false);
        const auto st = orch_.snapshot();
        if (changed) updateUi(st);

        // Report handling can show a dialog and pump window events, so read
        // visibility afterwards. Force a fresh frame on the first visible tick.
        const bool visible = windowVisible();
        if (visible && (changed || !wasVisible || st.running || tipPending_))
            render(st);
        wasVisible = visible;
        // Wake immediately on input. Background workers set dirty_, so keep
        // a bounded timeout for completion notifications even when minimized.
        SDL_WaitEventTimeout(nullptr, visible && (st.running || st.syncRunning ||
                             st.verifyRunning || tipPending_) ? 25 : 80);
    }

    orch_.shutdown();
    shutdown();
    return 0;
}

bool AppUI::init() {
    // Use the executable's icon group (app.rc) for both Windows icon sizes.
    SDL_SetHint(SDL_HINT_WINDOWS_INTRESOURCE_ICON, "1");
    SDL_SetHint(SDL_HINT_WINDOWS_INTRESOURCE_ICON_SMALL, "1");
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        return false;
    }
    if (!TTF_Init()) {
        SDL_Quit();
        return false;
    }

    window_ = SDL_CreateWindow("BackupVerifier — Verifica backup", 1000, 700,
                               SDL_WINDOW_RESIZABLE);
    if (!window_) {
        TTF_Quit();
        SDL_Quit();
        return false;
    }
    renderer_ = SDL_CreateRenderer(window_, nullptr);
    if (!renderer_) {
        SDL_DestroyWindow(window_);
        window_ = nullptr;
        TTF_Quit();
        SDL_Quit();
        return false;
    }

    const std::string fontPath = FindFont();
    fontBody_ = OpenFont(fontPath.c_str(), 15.0f);
    fontBold_ = OpenFont(fontPath.c_str(), 17.0f);
    defaultRecoveryFolder_ = DefaultRecoveryFolder();
    recoveryFolder_ = LoadRecoveryFolder(defaultRecoveryFolder_);
    return true;
}

void AppUI::shutdown() {
    FlushTextCache();
    if (fontBold_) TTF_CloseFont(fontBold_);
    if (fontBody_) TTF_CloseFont(fontBody_);
    if (renderer_) SDL_DestroyRenderer(renderer_);
    if (window_) SDL_DestroyWindow(window_);
    TTF_Quit();
    SDL_Quit();
    fontBold_ = fontBody_ = nullptr;
    renderer_ = nullptr;
    window_ = nullptr;
}

bool AppUI::hit(int mx, int my, const SDL_FRect& r) const {
    return mx >= r.x && mx < r.x + r.w && my >= r.y && my < r.y + r.h;
}

int AppUI::TipControlIdAt(const Layout& L, int mx, int my) const {
    // Same hit rectangles as drawing and click handling.
    if (hit(mx, my, L.startBtn)) return 1;
    if (hit(mx, my, L.saveProgChk)) return 2;
    if (hit(mx, my, L.snapBtn)) return 3;
    if (hit(mx, my, L.exportBtn)) return 4;
    if (hit(mx, my, L.caricaBtn)) return 5;
    if (hit(mx, my, L.resumeBtn)) return 6;
    if (hit(mx, my, L.syncBtn)) return 7;
    if (hit(mx, my, L.recoveryFolderBtn)) return 8;
    if (hit(mx, my, L.flushBtn)) return 9;
    return 0;
}

void AppUI::processEvents() {
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        switch (ev.type) {
            case SDL_EVENT_QUIT:
                quit_ = true;
                orch_.stop(); // let the worker wind down before the join
                break;
            case SDL_EVENT_WINDOW_EXPOSED:
            case SDL_EVENT_WINDOW_RESTORED:
                dirty_ = true;
                break;
            case SDL_EVENT_WINDOW_RESIZED:
                winW_ = ev.window.data1;
                winH_ = ev.window.data2;
                CloseContextMenu();
                dirty_ = true;
                break;
            case SDL_EVENT_MOUSE_MOTION:
                mouseInside_ = true; // M4: hover state is valid again
                dirty_ = true; // refresh hover highlights
                if (sliderDragging_) {
                    orch_.setVerifyPercent(SliderPercentFromX(static_cast<int>(ev.motion.x)));
                    dirty_ = true;
                }
                if (scrollbarDragging_) {
                    const float dy = static_cast<float>(ev.motion.y - scrollbarDragStartY_);
                    const float trackRange = static_cast<float>(scrollbarTrackH - scrollbarThumbH);
                    if (trackRange > 0) {
                        const float newRatio = std::clamp(scrollbarDragRatio_ + dy * (1.0f / trackRange), 0.0f, 1.0f);
                        const int visibleRows = listgeo::VisibleRows(scrollbarTrackH);
                        const int maxScroll = listgeo::MaxScroll(
                            static_cast<int>(filteredCache_.size()), visibleRows);
                        scroll_ = listgeo::ClampScroll(
                            static_cast<int>(newRatio * static_cast<float>(maxScroll)),
                            maxScroll);
                    }
                    dirty_ = true;
                }
                if (hDragging_) {
                    const float dx = static_cast<float>(ev.motion.x - hDragStartX_);
                    const int hTrackRange = hTrackW - hThumbW;
                    if (hTrackRange > 0) {
                        const float newRatio = std::clamp(hDragRatio_ + dx * (1.0f / static_cast<float>(hTrackRange)), 0.0f, 1.0f);
                        const int vw = winW_ - 2 * kMargin - 12;
                        const int maxSX = std::max(0, contentW_ - vw);
                        scrollX_ = std::clamp(static_cast<int>(newRatio * static_cast<float>(maxSX)), 0, maxSX);
                    }
                    dirty_ = true;
                }
                // Recover a release that happened outside the window or in a dialog.
                if (!(ev.motion.state & SDL_BUTTON_LMASK)) fieldDrag_ = false;
                if (fieldDrag_) { // drag extends the field selection (anchor held)
                    const bv::ScanOrchestrator::UiSnapshot dgs = orch_.snapshot();
                    const Layout dgl = ComputeLayout(winW_, winH_);
                    const int tx = static_cast<int>(ev.motion.x);
                    if (dgs.sourceFocus && !dgs.useSnapshot) {
                        caret_ = CaretFromPixelX(fontBody_, dgs.source, tx,
                                                 static_cast<int>(dgl.fieldX) + 6);
                        dirty_ = true;
                    } else if (dgs.destFocus) {
                        caret_ = CaretFromPixelX(fontBody_, dgs.dest, tx,
                                                 static_cast<int>(dgl.fieldX) + 6);
                        dirty_ = true;
                    }
                }
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
                if (ev.button.button == SDL_BUTTON_RIGHT) {
                    OnRightClick(static_cast<int>(ev.button.x), static_cast<int>(ev.button.y));
                } else if (ev.button.button == SDL_BUTTON_LEFT) {
                    fieldDrag_ = false; // only a new press inside a field can start a drag
                    // M4: repaint so a click-suppressed tooltip disappears.
                    dirty_ = true;
                    if (ctxOpen_) {
                        OnContextMenuClick(static_cast<int>(ev.button.x),
                                           static_cast<int>(ev.button.y));
                    } else {
                        OnMouseDown(static_cast<int>(ev.button.x), static_cast<int>(ev.button.y));
                    }
                }
                break;
            case SDL_EVENT_MOUSE_BUTTON_UP:
                if (ev.button.button == SDL_BUTTON_LEFT) fieldDrag_ = false;
                scrollbarDragging_ = false;
                hDragging_ = false;
                sliderDragging_ = false;
                break;
            case SDL_EVENT_WINDOW_MOUSE_ENTER:
                // M4: cursor back inside the window: hover/tooltips valid.
                mouseInside_ = true;
                dirty_ = true;
                break;
            case SDL_EVENT_WINDOW_FOCUS_LOST:
                fieldDrag_ = false;
                [[fallthrough]];
            case SDL_EVENT_WINDOW_MOUSE_LEAVE:
                // M4: cursor outside the window (or window unfocused, e.g.
                // alt-tab): drop hover/tooltip state so nothing stays pending
                // or drawn, and stop the busy tooltip repaint.
                mouseInside_ = false;
                tipHoverId_ = 0;
                tipEnterTicks_ = 0;
                tipPending_ = false;
                tipSuppressedId_ = 0;
                dirty_ = true;
                break;
            case SDL_EVENT_MOUSE_WHEEL:
                // `mouse_x/mouse_y` are the cursor position; `x/y` are only the
                // scroll deltas, so the list-hit test must use the cursor.
                if (ev.wheel.y != 0.0f &&
                    isPointerOverList(ev.wheel.mouse_x, ev.wheel.mouse_y)) {
                    float dy = ev.wheel.y;
                    if (ev.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) dy = -dy;
                    wheelAccum_ += dy;
                    const int ticks = static_cast<int>(wheelAccum_);
                    if (ticks != 0) {
                        wheelAccum_ -= static_cast<float>(ticks);
                        // The Tempistiche view has its own line model.
                        if (filter_ == kFilterTimings) {
                            timingScroll_ = std::max(0, timingScroll_ - ticks);
                        } else {
                            scroll_ -= ticks;
                        }
                        dirty_ = true;
                    }
                }
                break;
            case SDL_EVENT_KEY_DOWN:
                OnKeyDown(static_cast<unsigned int>(ev.key.key), ev.key.repeat);
                break;
            case SDL_EVENT_TEXT_INPUT:
                OnTextInput(ev.text.text);
                break;
            default:
                break;
        }
    }
}

void AppUI::OnMouseDown(int mx, int my) {
    const Layout L = ComputeLayout(winW_, winH_);

    // M4: a left click suppresses the tooltip of the control under the
    // cursor until the hover target changes, so no tooltip pops up on the
    // button the user just pressed (0 when no control is hit: no effect).
    tipSuppressedId_ = TipControlIdAt(L, mx, my);

    const bv::ScanOrchestrator::UiSnapshot st = orch_.snapshot();
    const bool running = st.running;
    const bool offline = st.useSnapshot;

    if (st.busy() && (hit(mx, my, L.sourceField) || hit(mx, my, L.destField) ||
                      hit(mx, my, L.sourceBrowse) || hit(mx, my, L.destBrowse)))
        return;

    // Browse buttons first (they should not steal focus).
    if (hit(mx, my, L.sourceBrowse)) {
        std::wstring picked;
        if (BrowseFolder(picked)) {
            orch_.setSource(picked);
            orch_.useLiveSource(); // manual source: back to live enumeration
            if (st.sourceFocus) caret_ = picked.size(); // replacement, not edit
            ClearSelection();
            dirty_.store(true);
        }
        return;
    }
    if (hit(mx, my, L.destBrowse)) {
        std::wstring picked;
        if (BrowseFolder(picked)) {
            orch_.setDest(picked);
            if (st.destFocus) caret_ = picked.size();
            ClearSelection();
            dirty_.store(true);
        }
        return;
    }

    // Path fields: click moves the caret (single click collapses any
    // selection), drag extends the selection, double-click selects a word.
    if (hit(mx, my, L.sourceField)) {
        if (offline) return; // source field is disabled while offline
        const Uint64 now = SDL_GetTicks();
        const bool dbl = st.sourceFocus && lastClickField_ == 1 &&
                         now - lastClickTicks_ < 500;
        orch_.setSourceFocus(true);
        orch_.setDestFocus(false);
        const size_t pos =
            CaretFromPixelX(fontBody_, st.source, mx, static_cast<int>(L.fieldX) + 6);
        if (dbl) {
            SelectWord(st.source, pos, selAnchor_, caret_);
        } else {
            caret_ = pos;
            selAnchor_ = pos;
        }
        lastClickTicks_ = now;
        lastClickField_ = 1;
        fieldDrag_ = true;
        SDL_StartTextInput(window_);
        dirty_.store(true);
        return;
    }
    if (hit(mx, my, L.destField)) {
        const Uint64 now = SDL_GetTicks();
        const bool dbl = st.destFocus && lastClickField_ == 2 &&
                         now - lastClickTicks_ < 500;
        orch_.setDestFocus(true);
        orch_.setSourceFocus(false);
        const size_t pos =
            CaretFromPixelX(fontBody_, st.dest, mx, static_cast<int>(L.fieldX) + 6);
        if (dbl) {
            SelectWord(st.dest, pos, selAnchor_, caret_);
        } else {
            caret_ = pos;
            selAnchor_ = pos;
        }
        lastClickTicks_ = now;
        lastClickField_ = 2;
        fieldDrag_ = true;
        SDL_StartTextInput(window_);
        dirty_.store(true);
        return;
    }
    if (st.sourceFocus || st.destFocus) {
        orch_.setSourceFocus(false);
        orch_.setDestFocus(false);
        ClearSelection();
        lastClickField_ = 0;
        SDL_StopTextInput(window_);
        dirty_.store(true);
    }

    // NOTE: no mode/case widgets here anymore. The verify slider below is the
    // only Size/Content selector (0% = Size, >0% = Content); Presence and the
    // case-sensitivity toggle live on as engine/CLI features only.

    // Back-end selection row (Auto / Win32 / MFT).
    {
        const int br = 90;
        struct BE { EnumeratorBackend v; const wchar_t* label; };
        const BE bes[] = {{EnumeratorBackend::Auto, L"Auto"},
                          {EnumeratorBackend::Win32, L"Win32"},
                          {EnumeratorBackend::Mft, L"MFT"}};
        for (int i = 0; i < 3; ++i) {
            const int x = kMargin + 100 + i * br;
            const SDL_FRect r{static_cast<float>(x), static_cast<float>(L.y3 + 2),
                              static_cast<float>(br - 12), 22.0f};
            if (hit(mx, my, r)) {
                orch_.setBackend(bes[i].v);
                dirty_.store(true);
            }
        }
    }

    // Partial-verify row: three peer pattern toggles (not a dropdown) plus a
    // draggable percent slider (-/+ step by 1) with explicit end labels.
    // the controller ignores it otherwise. Percent 0 means size comparison
    // (mapped to Size at scan start); the row geometry below must match the
    // draw code exactly.
    {
        // Grayed out at 0%/100%: the pattern is meaningless there, so clicks
        // are ignored (mirrors the disabled look in the draw code).
        const bool patEnabled = st.verifyPercent > 0 && st.verifyPercent < 100;
        for (int i = 0; i < 3; ++i) {
            if (patEnabled && hit(mx, my, VerifyPatRect(i, L.y3b + 2))) {
                orch_.setVerifyPattern(static_cast<PartialPattern>(i));
                dirty_.store(true);
            }
        }
        const SDL_FRect rMinus{static_cast<float>(kVerifyMinusX),
                               static_cast<float>(L.y3b + 2),
                               static_cast<float>(kVerifyBtnW), 22.0f};
        const SDL_FRect rSlider{static_cast<float>(kVerifySliderX),
                                static_cast<float>(L.y3b + 2),
                                static_cast<float>(kVerifySliderW), 22.0f};
        const SDL_FRect rPlus{static_cast<float>(kVerifyPlusX),
                              static_cast<float>(L.y3b + 2),
                              static_cast<float>(kVerifyBtnW), 22.0f};
        // The -/+ fine buttons are disabled at the ends of the range.
        if (st.verifyPercent > 0 && hit(mx, my, rMinus)) {
            orch_.setVerifyPercent(st.verifyPercent - 1); // fine adjust
            dirty_.store(true);
        }
        if (hit(mx, my, rSlider)) {
            orch_.setVerifyPercent(SliderPercentFromX(mx));
            sliderDragging_ = true;
            dirty_.store(true);
        }
        if (st.verifyPercent < 100 && hit(mx, my, rPlus)) {
            orch_.setVerifyPercent(st.verifyPercent + 1); // fine adjust
            dirty_.store(true);
        }
    }

    // NOTE: no thread-selection widgets. Thread count is Auto (resolved from
    // the IO class); manual override lives on as engine/CLI `--threads` only.

    // Phase 4: checkpoint interval steppers (only while a session is armed
    // and no scan is running; 0 = that trigger off).
    {
        const bool enabled = saveProgress_ && !running;
        const SDL_FRect rRowsMinus{static_cast<float>(kCkptRowsMinusX),
                                   static_cast<float>(L.yCkpt), static_cast<float>(kCkptBtnW),
                                   static_cast<float>(kCkptCtlH)};
        const SDL_FRect rRowsPlus{static_cast<float>(kCkptRowsPlusX),
                                  static_cast<float>(L.yCkpt), static_cast<float>(kCkptBtnW),
                                  static_cast<float>(kCkptCtlH)};
        const SDL_FRect rSecsMinus{static_cast<float>(kCkptSecsMinusX),
                                   static_cast<float>(L.yCkpt), static_cast<float>(kCkptBtnW),
                                   static_cast<float>(kCkptCtlH)};
        const SDL_FRect rSecsPlus{static_cast<float>(kCkptSecsPlusX),
                                  static_cast<float>(L.yCkpt), static_cast<float>(kCkptBtnW),
                                  static_cast<float>(kCkptCtlH)};
        if (enabled && hit(mx, my, rRowsMinus)) {
            orch_.setCheckpointRows(StepLadder(st.checkpointRows, kCkptRowsLadder, kCkptRowsN, -1));
            dirty_.store(true);
        }
        if (enabled && hit(mx, my, rRowsPlus)) {
            orch_.setCheckpointRows(StepLadder(st.checkpointRows, kCkptRowsLadder, kCkptRowsN, +1));
            dirty_.store(true);
        }
        if (enabled && hit(mx, my, rSecsMinus)) {
            orch_.setCheckpointSecs(StepLadder(st.checkpointSecs, kCkptSecsLadder, kCkptSecsN, -1));
            dirty_.store(true);
        }
        if (enabled && hit(mx, my, rSecsPlus)) {
            orch_.setCheckpointSecs(StepLadder(st.checkpointSecs, kCkptSecsLadder, kCkptSecsN, +1));
            dirty_.store(true);
        }
    }

    if (hit(mx, my, L.startBtn)) {
        if (st.pauseSaving) return;
        if (st.canPause) {
            using Kind = CtxMenuItem::Kind;
            CloseContextMenu();
            ctxItems_.push_back({"Pausa e salva…", {}, Kind::PauseSave});
            ctxItems_.push_back({"Interrompi senza salvare", {}, Kind::StopScan});
            ctxItems_.push_back({"Continua scansione", {}, Kind::ContinueScan});
            ShowContextMenu(static_cast<int>(L.startBtn.x),
                            static_cast<int>(L.startBtn.y + L.startBtn.h));
        } else if (running || st.syncRunning || st.verifyRunning) {
            orch_.stop();
        } else {
            startScanFromUi();
        }
        dirty_.store(true);
        return;
    }
    if (hit(mx, my, L.snapBtn) && !st.busy()) {
        std::wstring file;
        if (BrowseSaveFile(file, L"backup_index.bin")) {
            if (orch_.startSnapshotScan(file)) {
                standby_.startScan();
                resultsReadySeen_ = false;
            }
        }
        dirty_.store(true);
    }
    if (hit(mx, my, L.exportBtn) && !running && !st.verifyRunning && !st.syncRunning) {
        std::wstring file;
        if (BrowseSaveFile(file, L"risultati.csv")) {
            syncResultsCache(orch_.snapshot());
            PollVerifyReport();
            PollSyncReport();
            orch_.exportCsv(file, &uiResults_);
        }
        dirty_.store(true);
    }
    if (hit(mx, my, L.caricaBtn) && !st.busy()) {
        onLoadSnapshot();
        dirty_.store(true);
    }
    if (hit(mx, my, L.saveProgChk) && !running) {
        saveProgress_ = !saveProgress_;
        dirty_.store(true);
    }
    if (hit(mx, my, L.recoveryFolderBtn) && !running) {
        onChangeRecoveryFolder();
        dirty_.store(true);
    }
    if (hit(mx, my, L.resumeBtn) && !st.busy()) {
        onLoadResumeSession();
        dirty_.store(true);
    }
    if (hit(mx, my, L.flushBtn) && !st.syncRunning) {
        forceFlush_ = !forceFlush_;
        dirty_.store(true);
        return;
    }
    if (hit(mx, my, L.syncBtn) && !running && !st.verifyRunning && !st.syncRunning &&
        !st.checkpointAborted) {
        onSyncAll();
        dirty_.store(true);
    }
    // Standby checkbox: toggling is always allowed, even mid-run (the main
    // use case is arming it after AVVIA and walking away).
    if (hit(mx, my, StandbyRect(winW_, L.metricsY))) {
        standby_.toggle(st);
        dirty_.store(true);
    }

    // Filters (7 problem views + the Tempistiche timings view).
    const int fr = 92;
    for (int i = 0; i < 8; ++i) {
        const int x = kMargin + i * fr;
        const SDL_FRect r{static_cast<float>(x), static_cast<float>(L.y8),
                          static_cast<float>(fr - 8), 26.0f};
        if (hit(mx, my, r)) {
            filter_ = static_cast<uint8_t>(i);
            scroll_ = 0;
            timingScroll_ = 0;
            CloseContextMenu();
            // The Tempistiche view never reads the filtered problems cache.
            if (i != kFilterTimings) rebuildFilteredCache();
            dirty_.store(true);
        }
    }

    // Multi-selection bar above the list.
    {
        const bool listSelectable = !st.running && filter_ != kFilterTimings &&
                                    filter_ != kFilterIdentical &&
                                    !filteredCache_.empty();
        if (listSelectable && hit(mx, my, L.selAllBtn)) {
            SelectAllVisibleRows(!AllVisibleRowsSelected());
            dirty_.store(true);
            return;
        }
        if (!st.running && !rowSel_.selected().empty() && hit(mx, my, L.selNoneBtn)) {
            ClearRowSelection();
            dirty_.store(true);
            return;
        }
        if (GroupSyncBlock(st) != SyncBlock::Busy && !rowSel_.selected().empty() &&
            hit(mx, my, L.selectionActionsBtn)) {
            OpenSelectionMenu(static_cast<int>(L.selectionActionsBtn.x),
                              static_cast<int>(L.selectionActionsBtn.y + L.selectionActionsBtn.h));
            return;
        }
    }

    // Results-list row checkboxes: fixed left gutter; the path/status text
    // scrolls horizontally but the checkbox does not. M6: locked (inert) while
    // a scan runs; the checks already set stay visible. M8: the row under the
    // cursor comes from the pure listgeo::RowIndexAt, so a click outside the
    // drawn rows (partial bottom strip, scroll clamping) is always inert.
    if (!st.running && filter_ != kFilterTimings && filter_ != kFilterIdentical &&
        !filteredCache_.empty()) {
        const int idx = listgeo::RowIndexAt(
            L.yList, L.listBottom, scroll_,
            static_cast<int>(filteredCache_.size()), mx, my, kMargin,
            kMargin + kRowCheckHitW);
        if (idx >= 0) {
            const bool shift = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
            ToggleRowSelection(static_cast<size_t>(idx), shift);
            dirty_.store(true);
            return;
        }
    }

    // Tempistiche view: A/B side selector at the top of the list area.
    if (filter_ == kFilterTimings) {
        const SDL_FRect ra{static_cast<float>(kMargin), static_cast<float>(L.yList),
                           static_cast<float>(kTimingSideW), static_cast<float>(kTimingSideH)};
        const SDL_FRect rb{static_cast<float>(kMargin + kTimingSideW + kTimingSideGap),
                           static_cast<float>(L.yList),
                           static_cast<float>(kTimingSideW), static_cast<float>(kTimingSideH)};
        if (hit(mx, my, ra) && timingSide_ != 0) {
            timingSide_ = 0;
            timingScroll_ = 0;
            dirty_.store(true);
            return;
        }
        if (hit(mx, my, rb) && timingSide_ != 1) {
            timingSide_ = 1;
            timingScroll_ = 0;
            dirty_.store(true);
            return;
        }
    }

    // Scrollbar click/drag start. Geometry is written to the members (no
    // shadowing locals) so the motion-drag handler reads the same values.
    constexpr int scrollbarW = 12;
    scrollbarTrackX = winW_ - kMargin - scrollbarW;
    if (mx >= scrollbarTrackX && mx < winW_ - kMargin &&
        my >= L.yList && my < L.listBottom) {
        scrollbarTrackY = L.yList;
        scrollbarTrackH = L.listBottom - L.yList;
        const auto& rows = filteredCache_;
        const int visibleRows = listgeo::VisibleRows(scrollbarTrackH);
        const int maxScroll = listgeo::MaxScroll(static_cast<int>(rows.size()), visibleRows);
        scroll_ = listgeo::ClampScroll(scroll_, maxScroll);
        const float ratio = rows.empty() ? 1.0f
            : static_cast<float>(visibleRows) / static_cast<float>(rows.size());
        const int thumbH = std::max(20, static_cast<int>(scrollbarTrackH * ratio));
        const int trackRange = scrollbarTrackH - thumbH;
        const float scrollRatio = maxScroll > 0
            ? static_cast<float>(scroll_) / static_cast<float>(maxScroll)
            : 0.0f;
        const int thumbY = scrollbarTrackY + (trackRange > 0
            ? static_cast<int>(scrollRatio * static_cast<float>(trackRange))
            : 0);

        if (my >= thumbY && my < thumbY + thumbH) {
            scrollbarDragging_ = true;
            scrollbarDragStartY_ = my;
            scrollbarDragRatio_ = scrollRatio;
        } else {
            // Click on track: center the thumb on the click position.
            const float clickRatio = trackRange > 0
                ? static_cast<float>(my - scrollbarTrackY - thumbH / 2) /
                  static_cast<float>(trackRange)
                : 0.0f;
            scroll_ = std::clamp(static_cast<int>(clickRatio * static_cast<float>(maxScroll)),
                                 0, maxScroll);
        }
        dirty_.store(true);
    }

    // Horizontal scrollbar click/drag start: same model, transposed.
    if (mx >= kMargin && mx < winW_ - kMargin - 12 &&
        my >= L.hTrackY && my < L.hTrackY + 12) {
        hTrackY = L.hTrackY;
        hTrackW = winW_ - 2 * kMargin - 12;
        const int maxScrollX = std::max(0, contentW_ - hTrackW);
        scrollX_ = std::clamp(scrollX_, 0, maxScrollX);
        const float hRatio = contentW_ <= 0 ? 1.0f
            : static_cast<float>(hTrackW) / static_cast<float>(contentW_);
        const int thumbW = std::max(20, static_cast<int>(hTrackW * hRatio));
        const int hRange = hTrackW - thumbW;
        const float hScrollRatio = maxScrollX > 0
            ? static_cast<float>(scrollX_) / static_cast<float>(maxScrollX)
            : 0.0f;
        const int thumbX = kMargin + (hRange > 0
            ? static_cast<int>(hScrollRatio * static_cast<float>(hRange))
            : 0);
        hThumbX = thumbX;
        hThumbW = thumbW;

        if (mx >= thumbX && mx < thumbX + thumbW) {
            hDragging_ = true;
            hDragStartX_ = mx;
            hDragRatio_ = hScrollRatio;
        } else {
            // Click on track: center the thumb on the click position.
            const float clickRatio = hRange > 0
                ? static_cast<float>(mx - kMargin - thumbW / 2) /
                  static_cast<float>(hRange)
                : 0.0f;
            scrollX_ = std::clamp(static_cast<int>(clickRatio * static_cast<float>(maxScrollX)),
                                  0, maxScrollX);
        }
        dirty_.store(true);
    }

    dirty_.store(true);
}

void AppUI::OnRightClick(int mx, int my) {
    CloseContextMenu();
    const Layout L = ComputeLayout(winW_, winH_);
    if (hit(mx, my, L.resumeBtn)) {
        const auto st = orch_.snapshot();
        if (!st.busy() && st.useResume) {
            using Kind = CtxMenuItem::Kind;
            ctxItems_.push_back({"Scegli un altro file…", {}, Kind::ChooseResume});
            ctxItems_.push_back({"Annulla ripresa", {}, Kind::ClearResume});
        }
        ShowContextMenu(mx, my);
        return;
    }
    // Same list area as DrawResultsList, excluding the scrollbar strip.
    constexpr int scrollbarW = 12;
    const int listRight = winW_ - kMargin - scrollbarW;
    if (mx < kMargin || mx >= listRight || my < L.yList || my >= L.listBottom) {
        dirty_ = true;
        return;
    }
    if (filter_ == kFilterIdentical || filter_ == kFilterTimings || filteredCache_.empty()) {
        dirty_ = true;
        return;
    }
    // Same rule as the checkbox hit-test (listgeo::RowIndexAt): only fully
    // drawn rows respond, the partial bottom strip is inert.
    const int idx = listgeo::RowIndexAt(
        L.yList, L.listBottom, scroll_, static_cast<int>(filteredCache_.size()),
        mx, my, kMargin, listRight);
    if (idx < 0) {
        dirty_ = true;
        return;
    }
    const FileResult& p = *filteredCache_[idx];
    if (p.relativePath.empty()) {
        dirty_ = true; // root-level error row: nothing to select in Explorer
        return;
    }

    const bv::ScanOrchestrator::UiSnapshot vs = orch_.snapshot();
    if (CanVerify(vs) && IsVerifiableRow(p)) {
        ctxItems_.push_back({"Riscansiona", p.relativePath, CtxMenuItem::Kind::Verify});
    }

    if (GroupSyncBlock(vs) == SyncBlock::None && uiResults_.enumerationComplete) {
        for (size_t i = 0; i < std::size(kManualActions); ++i) {
            if (kManualActions[i].AppliesTo(p)) {
                ctxItems_.push_back({kManualActions[i].label, p.relativePath,
                                     CtxMenuItem::Kind::ManualSync, false, i});
            }
        }
    }

    // One item per side whose path exists right now; a missing side simply
    // contributes no item (e.g. Missing shows only A, Extra only B). The A
    // side is never offered for offline/snapshot results (see resultsOffline_).
    const auto existsSide = [](const std::wstring& root, const std::wstring& rel,
                               std::wstring& out) {
        if (root.empty()) return false;
        out = pathutil::MakeAbsolute(pathutil::NormalizeRoot(root), rel);
        std::error_code ec;
        return std::filesystem::exists(out, ec) && !ec;
    };
    std::wstring cand;
    if (!resultsOffline_ && existsSide(resultsSourceRoot_, p.relativePath, cand) &&
        IsExplorerSafePath(cand)) {
        ctxItems_.push_back({"Apri A in Esplora risorse", cand});
    }
    if (existsSide(resultsDestRoot_, p.relativePath, cand) && IsExplorerSafePath(cand)) {
        ctxItems_.push_back({"Apri B in Esplora risorse", cand});
    }
    ShowContextMenu(mx, my);
}

void AppUI::OpenSelectionMenu(int mx, int my) {
    CloseContextMenu();
    const auto st = orch_.snapshot();
    const auto rows = SelectedRows();
    if (rows.empty()) return;

    using Kind = CtxMenuItem::Kind;
    if (CanVerify(st)) {
        const auto count = std::count_if(rows.begin(), rows.end(), [](const FileResult* row) {
            return IsVerifiableRow(*row);
        });
        if (count > 0) {
            ctxItems_.push_back({"Riscansiona selezionati (" + std::to_string(count) + ")",
                                 {}, Kind::Verify, true});
        }
    }

    const SyncBlock block = GroupSyncBlock(st);
    if (block == SyncBlock::None && uiResults_.enumerationComplete) {
        ctxItems_.push_back({"Sincronizza A -> B", {}, Kind::DirectionalSync, true});
        ctxItems_.push_back({"Sincronizza B -> A", {}, Kind::DirectionalSync, true, 0, true});
        for (size_t i = 0; i < std::size(kManualActions); ++i) {
            const auto& action = kManualActions[i];
            const auto count = std::count_if(rows.begin(), rows.end(), [&](const FileResult* row) {
                return action.AppliesTo(*row);
            });
            if (count > 0) {
                ctxItems_.push_back({std::string(action.label) + " (" + std::to_string(count) + ")",
                                     {}, Kind::ManualSync, true, i});
            }
        }
    }
    if (ctxItems_.empty()) {
        localNote_ = SyncBlockNote(block);
        if (localNote_.empty()) localNote_ = L"Nessuna azione disponibile per la selezione.";
    }
    ShowContextMenu(mx, my);
}

void AppUI::ShowContextMenu(int mx, int my) {
    if (ctxItems_.empty()) {
        dirty_ = true;
        return;
    }

    // Size the menu from the longest label, then clamp it inside the window.
    int maxTw = 0;
    const SDL_Color col{kTextHi.r, kTextHi.g, kTextHi.b, kTextHi.a};
    for (const auto& it : ctxItems_) {
        int tw = 0, th = 0;
        if (TextTextureCached(renderer_, fontBody_, it.labelUtf8, col, tw, th)) {
            maxTw = std::max(maxTw, tw);
        }
    }
    ctxW_ = maxTw + 2 * kCtxPadX;
    const int count = static_cast<int>(ctxItems_.size());
    ctxRowH_ = std::clamp((winH_ - 8 - 2 * kCtxPadY) / count, 18, kCtxRowH);
    ctxH_ = count * ctxRowH_ + 2 * kCtxPadY;
    ctxX_ = std::clamp(mx, 4, std::max(4, winW_ - ctxW_ - 4));
    ctxY_ = std::clamp(my, 4, std::max(4, winH_ - ctxH_ - 4));
    ctxOpen_ = true;
    dirty_ = true;
}

void AppUI::OnContextMenuClick(int mx, int my) {
    size_t hitIdx = ctxItems_.size();
    for (size_t i = 0; i < ctxItems_.size(); ++i) {
        const int iy = ctxY_ + kCtxPadY + static_cast<int>(i) * ctxRowH_;
        if (mx >= ctxX_ && mx < ctxX_ + ctxW_ && my >= iy && my < iy + ctxRowH_) {
            hitIdx = i;
            break;
        }
    }
    CtxMenuItem item;
    if (hitIdx < ctxItems_.size()) item = std::move(ctxItems_[hitIdx]);
    CloseContextMenu();
    using Kind = CtxMenuItem::Kind;
    if (item.kind == Kind::Verify || item.kind == Kind::ManualSync ||
        item.kind == Kind::DirectionalSync) {
        PollVerifyReport();
        PollSyncReport();
    }
    switch (item.kind) {
        case Kind::Verify: RequestVerify(item); break;
        case Kind::ManualSync: RequestSyncAction(item); break;
        case Kind::DirectionalSync: onSyncSelection(item.toA); break;
        case Kind::PauseSave: onPauseSave(); break;
        case Kind::StopScan:
            orch_.stopWithoutSaving();
            break;
        case Kind::ContinueScan: break;
        case Kind::ChooseResume: chooseResumeSession(); break;
        case Kind::ClearResume:
            if (!orch_.snapshot().busy()) orch_.clearResume();
            break;
        case Kind::Explorer: {
            std::error_code ec;
            if (!item.path.empty() && std::filesystem::exists(item.path, ec) && !ec) {
                OpenInExplorer(item.path);
            }
            break;
        }
    }
    dirty_ = true;
}

bool AppUI::CanVerify(const bv::ScanOrchestrator::UiSnapshot& st) const {
    return st.inputsMatchResults && resultsReadySeen_ && !resultsOffline_ && !st.busy() &&
           !resultsSourceRoot_.empty() &&
           !resultsDestRoot_.empty();
}

void AppUI::RequestVerify(const CtxMenuItem& item) {
    const auto st = orch_.snapshot();
    if (!CanVerify(st)) return;

    std::vector<std::wstring> paths;
    size_t skipped = 0;
    if (item.selection) {
        for (const FileResult* row : SelectedRows()) {
            if (IsVerifiableRow(*row)) paths.push_back(row->relativePath);
            else ++skipped;
        }
    } else {
        for (const FileResult& row : uiResults_.problems) {
            if (row.relativePath == item.path && IsVerifiableRow(row)) {
                paths.push_back(row.relativePath);
                break;
            }
        }
    }
    if (paths.empty()) {
        localNote_ = L"Nessun file da riscansionare.";
        return;
    }

    bv::ScanOrchestrator::SingleVerifyParams params;
    params.sourceRoot = resultsSourceRoot_; // frozen with the displayed rows
    params.destRoot = resultsDestRoot_;
    params.percent = st.verifyPercent; // current GUI settings, not the run's
    params.pattern = st.verifyPattern;
    if (orch_.requestVerifySelection(params, std::move(paths))) {
        standby_.clearPending();
        verifySelection_ = item.selection;
        verifySkipped_ = skipped;
        localNote_.clear();
    } else {
        localNote_ = L"Impossibile avviare la riscansione.";
    }
}

void AppUI::PollVerifyReport() {
    bv::ScanOrchestrator::VerifyReport report;
    if (!orch_.takeVerifyReport(report)) return;
    const bool updated = !report.rows.empty() &&
        (verifySelection_ ? bv::ApplySingleResults(uiResults_, report.rows) > 0
                          : bv::ApplySingleResult(uiResults_, report.rows.front()));
    if (updated) {
        rebuildFilteredCache();
        PruneRowSelection();
    }
    if (verifySelection_ || report.cancelled || report.failed) {
        size_t resolved = 0, errors = 0;
        for (const FileResult& row : report.rows) {
            switch (row.status) {
                case Status::Identical:
                case Status::IdenticalPartial: ++resolved; break;
                case Status::ReadError:
                case Status::AccessDenied:
                case Status::ChangedDuringScan: ++errors; break;
                default: break;
            }
        }
        const size_t checked = report.rows.size();
        localNote_ = L"Riscansione: " + std::to_wstring(checked) + L" verificate, " +
                     std::to_wstring(resolved) + L" senza differenze rilevate, " +
                     std::to_wstring(checked - resolved - errors) + L" ancora diverse, " +
                     std::to_wstring(errors) + L" con errori, " +
                     std::to_wstring(verifySkipped_) + L" saltate.";
        if (report.cancelled || report.failed) {
            localNote_ += report.failed ? L" Errore interno." : L" Interrotta.";
            localNote_ += L" Non verificate: " + std::to_wstring(report.total - checked) + L".";
        }
        if (verifySelection_) {
            MessageBoxW(nullptr, localNote_.c_str(), L"Riscansione selezionati",
                        report.failed || errors > 0 ? MB_ICONWARNING : MB_ICONINFORMATION);
        }
    }
    dirty_.store(true);
}

void AppUI::RequestSyncAction(const CtxMenuItem& item) {
    localNote_ = SyncBlockNote(GroupSyncBlock(orch_.snapshot()));
    if (!localNote_.empty()) return;
    if (!uiResults_.enumerationComplete) {
        localNote_ = L"Scansione incompleta: ripetere il confronto.";
        return;
    }
    const ManualAction& action = kManualActions[item.manualAction];
    if (item.selection) {
        const auto rows = SelectedRows();
        std::vector<const FileResult*> compatible;
        std::vector<std::string> skipped;
        for (const FileResult* row : rows) {
            if (action.AppliesTo(*row)) {
                compatible.push_back(row);
            } else {
                skipped.push_back(pathutil::ToUtf8(row->relativePath) +
                                  ": azione non applicabile");
            }
        }
        auto plan = sync::BuildManualSelectionPlan(compatible, action.op, resultsSourceRoot_,
                                                   resultsDestRoot_, action.toA);
        plan.forceFlush = forceFlush_;
        plan.skipped.insert(plan.skipped.end(), std::make_move_iterator(skipped.begin()),
                            std::make_move_iterator(skipped.end()));
        const std::wstring title = pathutil::FromUtf8(action.label);
        ConfirmGroupSync(plan, title + L" (" + std::to_wstring(rows.size()) +
                               L" righe selezionate).", title);
        return;
    }

    const auto found = std::find_if(uiResults_.problems.begin(), uiResults_.problems.end(),
                                    [&](const FileResult& row) {
        return row.relativePath == item.path && action.AppliesTo(row);
    });
    if (found == uiResults_.problems.end()) {
        localNote_ = L"Azione non più disponibile per questa riga.";
        return;
    }
    bv::sync::SyncPlan plan = bv::sync::BuildSingleActionPlan(
        *found, action.op, resultsSourceRoot_, resultsDestRoot_, action.toA);
    if (plan.actions.empty()) {
        localNote_ = plan.skipped.empty()
                         ? L"Azione non eseguibile su questa riga."
                         : L"Azione saltata: " + pathutil::FromUtf8(plan.skipped[0]);
        dirty_.store(true);
        return;
    }
    plan.forceFlush = forceFlush_;
    const auto q = sync::SingleActionWarning(plan);
    if (!q.empty()) {
        if (MessageBoxW(nullptr, q.c_str(), L"Conferma operazione",
                        MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING) != IDYES) {
            dirty_.store(true);
            return;
        }
    }
    SubmitSync(plan, false);
}

void AppUI::onSyncAll() {
    PollSyncReport();
    if (resultsOffline_) {
        localNote_ = L"Sincronizzazione non disponibile: i risultati vengono da uno "
                     L"snapshot (lato A non live).";
        dirty_.store(true);
        return;
    }
    const bv::ScanOrchestrator::UiSnapshot st = orch_.snapshot();
    if (st.running || st.verifyRunning || st.syncRunning) {
        localNote_ = L"Attendi il termine dell'operazione in corso.";
        dirty_.store(true);
        return;
    }
    if (!st.inputsMatchResults || !resultsReadySeen_ || !st.sourceOk || !st.destinationOk ||
        resultsSourceRoot_.empty() || resultsDestRoot_.empty()) {
        localNote_ = L"Serve un confronto completato tra cartelle live.";
        dirty_.store(true);
        return;
    }
    bv::sync::SyncPlan plan =
        bv::sync::BuildSyncPlan(uiResults_, resultsSourceRoot_, resultsDestRoot_, true);
    plan.forceFlush = forceFlush_;
    if (plan.actions.empty()) {
        if (plan.skipped.empty()) {
            localNote_ = L"Niente da sincronizzare: B e gia uguale ad A.";
        } else {
            localNote_ = L"Niente da sincronizzare (" +
                         std::to_wstring(plan.skipped.size()) +
                         L" elementi non sincronizzabili).";
        }
        dirty_.store(true);
        return;
    }
    if (MessageBoxW(nullptr,
                    sync::SyncConfirmText(plan, L"Sincronizza tutto: rendi B uguale ad A.").c_str(),
                    L"Sincronizza tutto (A -> B)",
                    MB_OKCANCEL | MB_DEFBUTTON2 | MB_ICONWARNING) != IDOK) {
        dirty_.store(true);
        return;
    }
    SubmitSync(plan, true);
}

void AppUI::onSyncSelection(bool toA) {
    const bv::ScanOrchestrator::UiSnapshot st = orch_.snapshot();
    // M6: one predicate for buttons, hit-testing and this doer; notes are the
    // pre-M6 strings. M13: precedence is now Busy > Offline > NoResults, so
    // busy never surfaces a stale note. M9: the text lives in the pure
    // SyncBlockNote so it is unit-tested without SDL.
    const std::wstring blockNote = SyncBlockNote(GroupSyncBlock(st));
    if (!blockNote.empty()) {
        localNote_ = blockNote;
        dirty_.store(true);
        return;
    }
    const std::vector<std::wstring> rels = SelectedRelPaths();
    if (rels.empty()) {
        localNote_ = L"Nessuna riga selezionata.";
        dirty_.store(true);
        return;
    }
    bv::sync::SyncPlan plan = bv::sync::BuildSelectionPlan(
        uiResults_, rels, resultsSourceRoot_, resultsDestRoot_, toA);
    plan.forceFlush = forceFlush_;
    const std::wstring heading =
        L"Sincronizza selezionati (" + std::to_wstring(rels.size()) + L" righe): rendi " +
        (toA ? L"A uguale a B." : L"B uguale ad A.");
    const std::wstring title =
        toA ? L"Sincronizza selezionati (B -> A)" : L"Sincronizza selezionati (A -> B)";
    ConfirmGroupSync(plan, heading, title);
}

void AppUI::ConfirmGroupSync(const sync::SyncPlan& plan, const std::wstring& heading,
                             const std::wstring& title) {
    if (plan.actions.empty()) {
        localNote_ = plan.skipped.empty()
                         ? L"Nessuna azione eseguibile sulle righe selezionate."
                         : L"Azione saltata: " + pathutil::FromUtf8(plan.skipped[0]);
        dirty_.store(true);
        return;
    }
    if (MessageBoxW(nullptr, sync::SyncConfirmText(plan, heading).c_str(), title.c_str(),
                    MB_OKCANCEL | MB_DEFBUTTON2 | MB_ICONWARNING) != IDOK) {
        dirty_.store(true);
        return;
    }
    // Group runs always show the final report, like "Sincronizza tutto".
    SubmitSync(plan, true);
}

void AppUI::SubmitSync(const sync::SyncPlan& plan, bool global) {
    if (orch_.requestSync(plan)) {
        standby_.startSync();
        syncWasGlobal_ = global;
        syncPlanSkipped_ = plan.skipped.size();
        localNote_.clear();
    } else {
        localNote_ = L"Attendi il termine dell'operazione in corso.";
    }
    dirty_.store(true);
}

SyncBlock AppUI::GroupSyncBlock(const bv::ScanOrchestrator::UiSnapshot& st) const {
    // M13: Busy first (pure classifier), so a running operation always makes
    // the click inert instead of surfacing an Offline/NoResults note.
    return ClassifyGroupSync(
        resultsOffline_, st.running, st.verifyRunning, st.syncRunning,
        st.inputsMatchResults && resultsReadySeen_, st.sourceOk, st.destinationOk,
        !resultsSourceRoot_.empty() && !resultsDestRoot_.empty());
}

void AppUI::PollSyncReport() {
    bv::sync::SyncReport rep;
    if (!orch_.takeSyncReport(rep)) return;
    size_t failed = 0;
    std::wstring failedLines;
    size_t failsShown = 0;
    // M2: collect the converged rows first, then apply them all with ONE
    // batch call instead of rescanning uiResults_.problems per item.
    std::vector<FileResult> freshRows;
    freshRows.reserve(rep.doneCount);
    std::unordered_set<std::wstring> unfinished;
    for (const auto& item : rep.items) {
        if (!item.ok || item.cancelled) unfinished.insert(item.relativePath);
    }
    for (auto iter = rep.items.rbegin(); iter != rep.items.rend(); ++iter) {
        const auto& it = *iter; // the last action defines the final type
        if (it.ok && !it.cancelled) {
            // A replace can require a delete followed by a write at the same path.
            if (!unfinished.insert(it.relativePath).second) continue;
            // The action converged this path to Identical: retire the row
            // through the shared batch updater (no row = e.g. an ancestor dir
            // with no row of its own: nothing to do).
            FileResult fresh;
            fresh.status = Status::Identical;
            fresh.relativePath = it.relativePath;
            using Op = sync::SyncOp;
            const bool removed = it.op == Op::FileDelete || it.op == Op::DirDelete ||
                                 it.op == Op::LinkDelete;
            fresh.resolution = removed ? FileResult::Resolution::Removed
                                       : FileResult::Resolution::Matched;
            fresh.isDirectory = it.finalDirectory;
            freshRows.push_back(std::move(fresh));
        } else if (it.skipped || it.cancelled) {
            // No table change: skipped content stays visible on purpose.
        } else {
            ++failed;
            if (failsShown < 12) {
                std::wstring rel = it.relativePath;
                if (rel.size() > 60) rel = L"..." + rel.substr(rel.size() - 57);
                failedLines += L"\n- " + rel + L": " + it.message;
                ++failsShown;
            }
        }
    }
    if (!freshRows.empty()) bv::ApplySingleResults(uiResults_, freshRows);
    // M1b: rebuild the filtered cache BEFORE pruning the selection. The
    // batch apply above retired rows from uiResults_.problems, so
    // filteredCache_ now holds dangling pointers. PruneRowSelection ends with
    // refreshVisibleSelectionState, which dereferences every cached pointer;
    // rebuilding first refills the cache from the live problems so that read
    // is safe (and the later prune refresh recomputes the tri-state anyway).
    rebuildFilteredCache();
    PruneRowSelection();
    localNote_ = L"Sincronizzazione: " + std::to_wstring(rep.doneCount) + L" completate, " +
                 std::to_wstring(failed) + L" fallite, " +
                 std::to_wstring(rep.skippedCount + syncPlanSkipped_) + L" saltate.";
    if (rep.notExecuted) localNote_ += L" Non eseguite: " + std::to_wstring(rep.notExecuted) + L".";
    if (rep.diskFullAbort) localNote_ += L" Disco pieno.";
    if (rep.cancelled && !rep.diskFullAbort) localNote_ += L" Interrotta.";
    // A modal summary must not keep an unattended PC awake waiting for OK.
    if (standby_.finishSync(rep)) SuspendOnce();
    if (syncWasGlobal_ || failed > 0) {
        std::wstring box = localNote_;
        if (!failedLines.empty()) box += L"\nDettagli:" + failedLines;
        MessageBoxW(nullptr, box.c_str(), L"Sincronizzazione",
                    failed > 0 ? MB_ICONERROR : MB_ICONINFORMATION);
    }
    dirty_.store(true);
}

void AppUI::DrawContextMenu() {
    if (!ctxOpen_ || ctxItems_.empty()) return;
    float fmx = 0.0f, fmy = 0.0f;
    SDL_GetMouseState(&fmx, &fmy);
    FillRect(renderer_, ctxX_, ctxY_, ctxW_, ctxH_, kField);
    DrawRect(renderer_, ctxX_, ctxY_, ctxW_, ctxH_, kBorder);
    for (size_t i = 0; i < ctxItems_.size(); ++i) {
        const int iy = ctxY_ + kCtxPadY + static_cast<int>(i) * ctxRowH_;
        const bool hover = fmx >= ctxX_ && fmx < ctxX_ + ctxW_ &&
                           fmy >= iy && fmy < iy + ctxRowH_;
        if (hover) FillRect(renderer_, ctxX_ + 1, iy, ctxW_ - 2, ctxRowH_, kAccent);
        DrawTextVCenter(renderer_, fontBody_, ctxItems_[i].labelUtf8,
                        ctxX_ + kCtxPadX, iy, ctxRowH_, kTextHi);
    }
}

void AppUI::OpenInExplorer(const std::wstring& path) {
    // /select opens the containing folder with the item highlighted; for a
    // directory row this selects the directory inside its parent. The guard
    // stays here (not only at menu-build time) so no future caller can pass
    // an unvalidated argument to ShellExecuteW.
    if (!IsExplorerSafePath(path)) return;
    const std::wstring params = L"/select,\"" + path + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", params.c_str(), nullptr, SW_SHOWNORMAL);
}

bool AppUI::isPointerOverList(float wx, float wy) {
    (void)wx;
    const Layout L = ComputeLayout(winW_, winH_);
    return wy >= L.yList && wy < L.listBottom;
}

bool AppUI::EraseSelection(std::wstring& buf) {
    const size_t a = std::min(selAnchor_, buf.size());
    const size_t c = std::min(caret_, buf.size());
    if (a == c) return false;
    buf.erase(std::min(a, c), std::max(a, c) - std::min(a, c));
    caret_ = std::min(a, c);
    selAnchor_ = caret_;
    return true;
}

void AppUI::OnKeyDown(unsigned int key, bool repeat) {
    (void)repeat;
    bv::ScanOrchestrator::UiSnapshot st = orch_.snapshot();
    const bool inField = st.sourceFocus || st.destFocus;

    if (key == SDLK_RETURN) {
        startScanFromUi();
        return;
    }
    if (key == SDLK_ESCAPE) {
        if (ctxOpen_) {
            CloseContextMenu();
            dirty_.store(true);
            return;
        }
        if (inField) {
            orch_.setSourceFocus(false);
            orch_.setDestFocus(false);
            ClearSelection();
            lastClickField_ = 0;
            SDL_StopTextInput(window_);
            dirty_.store(true);
        }
        return;
    }
    if (!inField || st.busy()) return;

    const bool ctrl = (SDL_GetModState() & SDL_KMOD_CTRL) != 0;
    const bool shift = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
    std::wstring buf = st.sourceFocus ? st.source : st.dest;
    caret_ = std::min(caret_, buf.size());
    selAnchor_ = std::min(selAnchor_, buf.size());

    // Edits write the whole field back through the orchestrator.
    const auto commit = [&] {
        if (st.sourceFocus) orch_.setSource(buf);
        else orch_.setDest(buf);
        dirty_.store(true);
    };
    // Selection bounds, ordered.
    const auto selLo = [&] { return std::min(selAnchor_, caret_); };
    const auto selHi = [&] { return std::max(selAnchor_, caret_); };

    if (ctrl && key == SDLK_V) { // paste: replace the selection first
        if (SDL_HasClipboardText()) {
            char* clip = SDL_GetClipboardText();
            if (clip) {
                const std::wstring ws = FromUtf8(clip);
                SDL_free(clip);
                EraseSelection(buf);
                buf.insert(caret_, ws);
                caret_ += ws.size();
                ClearSelection();
                commit();
            }
        }
        return;
    }
    if (ctrl && key == SDLK_C) { // copy selection, else the whole field
        if (HasSelection()) {
            SDL_SetClipboardText(ToUtf8(buf.substr(selLo(), selHi() - selLo())).c_str());
        } else if (!buf.empty()) {
            SDL_SetClipboardText(ToUtf8(buf).c_str());
        }
        return;
    }
    if (ctrl && key == SDLK_X) { // cut selection, else clear the whole field
        if (HasSelection()) {
            SDL_SetClipboardText(ToUtf8(buf.substr(selLo(), selHi() - selLo())).c_str());
            EraseSelection(buf);
            commit();
        } else if (!buf.empty()) {
            SDL_SetClipboardText(ToUtf8(buf).c_str());
            buf.clear();
            caret_ = 0;
            ClearSelection();
            commit();
        }
        return;
    }
    if (ctrl && key == SDLK_A) { // select all
        selAnchor_ = 0;
        caret_ = buf.size();
        dirty_.store(true);
        return;
    }

    switch (key) {
        case SDLK_BACKSPACE:
            if (!EraseSelection(buf)) RemoveCodepointBefore(buf, caret_);
            commit();
            break;
        case SDLK_DELETE:
            if (EraseSelection(buf)) {
                commit();
            } else if (caret_ < buf.size()) {
                RemoveCodepointAt(buf, caret_);
                commit();
            }
            break;
        case SDLK_LEFT:
            if (shift) {
                caret_ = PrevCodepoint(buf, caret_);
            } else if (HasSelection()) {
                caret_ = selLo(); // collapse to the start
                ClearSelection();
            } else {
                caret_ = PrevCodepoint(buf, caret_);
            }
            dirty_.store(true);
            break;
        case SDLK_RIGHT:
            if (shift) {
                caret_ = NextCodepoint(buf, caret_);
            } else if (HasSelection()) {
                caret_ = selHi(); // collapse to the end
                ClearSelection();
            } else {
                caret_ = NextCodepoint(buf, caret_);
            }
            dirty_.store(true);
            break;
        case SDLK_HOME:
            caret_ = 0;
            if (!shift) ClearSelection();
            dirty_.store(true);
            break;
        case SDLK_END:
            caret_ = buf.size();
            if (!shift) ClearSelection();
            dirty_.store(true);
            break;
        default:
            break;
    }
}

void AppUI::OnTextInput(const char* text) {
    // Ctrl+letter combos (e.g. Ctrl+V) can also arrive as TEXT_INPUT; they are
    // handled in OnKeyDown, so never let them type into the field.
    if (SDL_GetModState() & SDL_KMOD_CTRL) return;
    bv::ScanOrchestrator::UiSnapshot st = orch_.snapshot();
    if (st.busy() || (!st.sourceFocus && !st.destFocus)) return;
    const std::wstring ws = FromUtf8(text);
    if (ws.empty()) return;
    std::wstring buf = st.sourceFocus ? st.source : st.dest;
    caret_ = std::min(caret_, buf.size());
    selAnchor_ = std::min(selAnchor_, buf.size());
    EraseSelection(buf); // typing replaces the selection
    buf.insert(caret_, ws);
    caret_ += ws.size();
    ClearSelection();
    if (st.sourceFocus) {
        orch_.setSource(buf);
    } else {
        orch_.setDest(buf);
    }
    dirty_.store(true);
}

void AppUI::startScanFromUi(bool resumeLoaded) {
    const auto st = orch_.snapshot();
    if (st.busy()) return;
    if (defaultRecoveryFolder_.empty()) {
        localNote_ = L"Cartella di lavoro per il salvataggio dei progressi non disponibile.";
        dirty_.store(true);
        return;
    }
    const auto working = std::filesystem::path(defaultRecoveryFolder_) / L"Working";
    std::wstring rootError;
    if (orch_.startLiveScan({recoveryFolder_, working.wstring(), saveProgress_, resumeLoaded}, &rootError)) {
        standby_.startScan();
        resultsReadySeen_ = false;
        localNote_.clear();
        ClearRowSelection();
        CloseContextMenu();
    } else if (!rootError.empty()) {
        MessageBoxW(nullptr, rootError.c_str(), L"Confronto non avviato", MB_OK | MB_ICONWARNING);
    }
}

// Toggle the offline comparison mode: load a snapshot (the source field is
// then disabled and the scan uses "compareFrom"), or switch back to a live
// source when a snapshot is already selected.
void AppUI::onLoadSnapshot() {
    if (orch_.snapshot().busy()) return;

    if (orch_.snapshot().useSnapshot) {
        // Second click: back to a live source enumeration.
        orch_.clearSnapshot();
        dirty_.store(true);
        return;
    }

    if (orch_.snapshot().sourceFocus || orch_.snapshot().destFocus) {
        orch_.setSourceFocus(false);
        orch_.setDestFocus(false);
        SDL_StopTextInput(window_);
    }

    std::wstring file;
    if (!BrowseOpenFile(file, L"Snapshot Backup Verifier (*.bin;*.bvs)", L"*.bin;*.bvs")) {
        return; // user cancelled the dialog
    }

    orch_.loadSnapshot(file);
    dirty_.store(true);
}

void AppUI::onPauseSave() {
    const auto st = orch_.snapshot();
    if (!st.canPause) return;
    std::wstring file;
    const auto name = pathutil::MakeSessionBaseNameNow(st.source) + L".bvss";
    if (!BrowseSaveFile(file, name.c_str(), true)) return;
    if (orch_.requestPause(std::move(file))) localNote_.clear();
}

void AppUI::onChangeRecoveryFolder() {
    std::wstring folder;
    if (!BrowseFolder(folder)) return;
    const auto bytes = static_cast<DWORD>((folder.size() + 1) * sizeof(wchar_t));
    const LSTATUS saved = RegSetKeyValueW(HKEY_CURRENT_USER, kRecoverySettings,
                                           kRecoveryFolderValue, REG_SZ, folder.c_str(), bytes);
    recoveryFolder_ = std::move(folder);
    localNote_ = L"Cartella dei checkpoint: " + recoveryFolder_;
    if (saved != ERROR_SUCCESS) localNote_ += L" (valida solo fino alla chiusura del programma).";
}

void AppUI::onLoadResumeSession() {
    if (orch_.snapshot().busy()) return;

    if (orch_.snapshot().useResume) {
        startScanFromUi(true);
        return;
    }
    chooseResumeSession();
}

void AppUI::chooseResumeSession() {
    const auto st = orch_.snapshot();
    if (st.busy()) return;
    if (st.sourceFocus || st.destFocus) {
        orch_.setSourceFocus(false);
        orch_.setDestFocus(false);
        SDL_StopTextInput(window_);
    }

    std::wstring file;
    if (!BrowseOpenFile(file, L"Sessione BVSS (*.bvss)", L"*.bvss", recoveryFolder_)) {
        return; // user cancelled the dialog
    }

    orch_.loadResumeSession(file);
    dirty_.store(true);
}

void AppUI::SuspendOnce() {
    // Sleep (standby, RAM stays powered) rather than hibernate: FALSE selects
    // suspend. Needs SE_SHUTDOWN_NAME, normally held by interactive users.
    if (!SetSuspendState(FALSE, FALSE, FALSE)) {
        MessageBoxW(nullptr, L"Standby non riuscito: privilegi insufficienti.",
                    L"CheckSyncFiles", MB_ICONWARNING | MB_OK);
    }
}

bool AppUI::IsRowSelected(const FileResult& row) const {
    return rowSel_.IsSelected(row.relativePath);
}

void AppUI::refreshVisibleSelectionState() {
#ifndef NDEBUG
    // M1e: invariant guard. Every pointer cached in filteredCache_ must
    // address a row inside the live uiResults_.problems storage. A stale
    // cache (pointer into a replaced/freed problems vector) would be caught
    // here instead of silently dereferencing freed memory below.
    const FileResult* base = uiResults_.problems.data();
    const size_t count = uiResults_.problems.size();
    for (const FileResult* r : filteredCache_) {
        assert(r >= base && r < base + count &&
               "filteredCache_ pointer outside uiResults_.problems (stale cache)");
    }
    assert(filteredKeys_.size() == filteredCache_.size() &&
           "filteredKeys_ must stay parallel to filteredCache_");
#endif
    // M8: cache only -- the pure helper (tests/test_ui_logic) recomputes the
    // tri-state from the selection + visible rows with identical semantics
    // (empty-path rows excluded, all/any flags).
    const VisibleSelectionState ts =
        ComputeVisibleSelectionStateByKeys(rowSel_, filteredKeys_);
    allVisibleSelected_ = ts.all;
    anyVisibleSelected_ = ts.any;
}

void AppUI::ToggleRowSelection(size_t idx, bool shift) {
    // M8: set + shift anchor live in the pure RowSelection class.
    // M12b: use the cached folded keys, never refold the visible list.
    rowSel_.Toggle(filteredKeys_, idx, shift);
    refreshVisibleSelectionState();
}

void AppUI::SelectAllVisibleRows(bool select) {
    // M8: pure selection operation (anchor at the first selectable row).
    // M14: use the cached folded keys, never refold the visible list.
    rowSel_.SelectAll(filteredKeys_, select);
    refreshVisibleSelectionState();
}

void AppUI::ClearRowSelection() {
    rowSel_.Clear();
    refreshVisibleSelectionState();
}

void AppUI::PruneRowSelection() {
    // M8: pure prune against the live result rows (and the anchor).
    rowSel_.Prune(uiResults_.problems);
    refreshVisibleSelectionState();
}

std::vector<std::wstring> AppUI::SelectedRelPaths() const {
    return rowSel_.SelectedRelPaths(uiResults_.problems);
}

std::vector<const FileResult*> AppUI::SelectedRows() const {
    auto remaining = rowSel_.selected();
    std::vector<const FileResult*> rows;
    rows.reserve(remaining.size());
    for (const FileResult& row : uiResults_.problems) {
        if (remaining.empty()) break;
        if (remaining.erase(pathutil::FoldForCompare(row.relativePath)) != 0) {
            rows.push_back(&row);
        }
    }
    return rows;
}

void AppUI::syncResultsCache(const bv::ScanOrchestrator::UiSnapshot& st) {
    if (st.resultsReady && !resultsReadySeen_) {
        // M1a: invalidate the filtered cache BEFORE swapping in the new
        // results. filteredCache_ holds pointers into the old uiResults_.
        // problems; once that vector is replaced those pointers dangle, and
        // any reader in between (ClearRowSelection -> refreshVisibleSelection
        // State) would dereference freed memory. Clearing first makes the
        // cache empty (safe to read) until rebuildFilteredCache refills it.
        filteredCache_.clear();
        filteredKeys_.clear();
        allVisibleSelected_ = false;
        anyVisibleSelected_ = false;
        uiResults_ = orch_.takeResults();
        resultsSourceRoot_ = st.resultsSource;
        resultsDestRoot_ = st.resultsDest;
        resultsOffline_ = st.lastUsedSnapshot;
        // Same hook: the timings belong to this run, so a new run always
        // replaces them (never stale, empty when the run timed nothing).
        uiDirTiming_ = orch_.dirTiming();
        uiHashCacheHits_ = st.hashCacheHits;
        resultsReadySeen_ = true;
        scroll_ = 0;
        timingScroll_ = 0;
        localNote_.clear(); // a new run replaces any sync feedback
        ClearRowSelection(); // checkboxes refer to the previous result set
        CloseContextMenu();
        rebuildFilteredCache();
    }
    if (!st.resultsReady) {
        resultsReadySeen_ = false;
        if (!uiResults_.problems.empty() || !resultsSourceRoot_.empty() || !resultsDestRoot_.empty()) {
            filteredCache_.clear();
            filteredKeys_.clear();
            uiResults_ = {};
            resultsSourceRoot_.clear();
            resultsDestRoot_.clear();
            ClearRowSelection();
            CloseContextMenu();
        }
    }
}

void AppUI::rebuildFilteredCache() {
    filteredCache_ = FilteredRows();
    // M12b: keep the folded keys parallel to the pointer cache (same
    // invalidation points); empty relativePath folds to an empty key.
    filteredKeys_.clear();
    filteredKeys_.reserve(filteredCache_.size());
    for (const FileResult* rp : filteredCache_) {
        filteredKeys_.push_back(pathutil::FoldForCompare(rp->relativePath));
    }
    scrollX_ = 0;
    // Widest row in pixels for the horizontal scrollbar: the longest
    // candidate by character count is measured once, so huge result sets
    // stay cheap (thumb sizing is proportional, exactness not required).
    contentW_ = 0;
    size_t longestChars = 0;
    std::wstring lhead, ltail;
    for (const FileResult* rp : filteredCache_) {
        std::wstring head, tail;
        RowHeadTail(*rp, head, tail);
        const size_t n = head.size() + tail.size();
        if (n > longestChars) {
            longestChars = n;
            lhead = head;
            ltail = tail;
        }
    }
    if (longestChars > 0) {
        contentW_ = kRowTextX + MeasureRowText(fontBody_, fontBold_, lhead, ltail) + 8;
    }
    refreshVisibleSelectionState();
}

std::vector<const bv::FileResult*> AppUI::FilteredRows() const {
    std::vector<const FileResult*> rows;
    const auto& ps = uiResults_.problems;
    rows.reserve(ps.size());
    for (const FileResult& p : ps) {
        switch (filter_) {
            case kFilterAll: rows.push_back(&p); break;
            case kFilterMissing: if (p.status == Status::Missing) rows.push_back(&p); break;
            case kFilterExtra: if (p.status == Status::Extra) rows.push_back(&p); break;
            case kFilterSize: if (p.status == Status::SizeMismatch) rows.push_back(&p); break;
            case kFilterContent:
                if (p.status == Status::ContentMismatch ||
                    p.status == Status::ContentMismatchPartial)
                    rows.push_back(&p);
                break;
            case kFilterErrors:
                if (p.status == Status::ReadError || p.status == Status::AccessDenied ||
                    p.status == Status::ChangedDuringScan)
                    rows.push_back(&p);
                break;
            case kFilterIdentical: break; // count only
            case kFilterTimings: break;  // dedicated view, no problem rows
            default: break;
        }
    }
    return rows;
}

void AppUI::updateUi(const bv::ScanOrchestrator::UiSnapshot& st) {
    syncResultsCache(st);
    PollVerifyReport();
    PollSyncReport();

    if (standby_.finishScan(st, uiResults_)) SuspendOnce();

    // Keep the live clock up to date even if frames are skipped.
    if (st.running) {
        if (!runStarted_) {
            runStarted_ = true;
            runStartTicks_ = SDL_GetTicks();
            lastLiveBytes_ = 0;
        }
        if (st.progress.bytes > 0) lastLiveBytes_ = st.progress.bytes;
    } else {
        runStarted_ = false;
    }
}

void AppUI::render(const bv::ScanOrchestrator::UiSnapshot& st) {
    SDL_SetRenderDrawColor(renderer_, kBg.r, kBg.g, kBg.b, kBg.a);
    SDL_RenderClear(renderer_);

    const Layout L = ComputeLayout(winW_, winH_);
    const bool running = st.running;
    const ScanProgress& progress = st.progress;
    const unsigned int threadCountUsed = st.threadCountUsed;
    const std::wstring& statusNote = st.statusNote;
    std::wstring footerMetrics;

    // Title
    DrawText(renderer_, fontBold_, "Backup Verifier — Confronto e sincronizzazione",
             kMargin, 10, kTextHi);

    // ---- Sorgente row ----
    DrawTextVCenter(renderer_, fontBody_, "Sorgente (A):", L.labelX, L.y1, kFieldH, kTextLo);
    FillRect(renderer_, L.fieldX, L.y1, L.fieldW, kFieldH, kField);
    std::wstring srcText = st.source;
    const bool editable = !st.busy();
    RGBA srcCol = editable ? kTextHi : kTextLo;
    if (st.useSnapshot) {
        srcText = L"[snap] " + BaseName(st.snapshotFile);
        srcCol = kTextLo;
    }
    DrawRect(renderer_, L.fieldX, L.y1, L.fieldW, kFieldH,
             editable && !st.useSnapshot && st.sourceFocus ? kAccent : kBorder);
    if (editable && st.sourceFocus && !st.useSnapshot) {
        // Selection highlight behind the text (classic input behavior).
        caret_ = std::min(caret_, st.source.size());
        selAnchor_ = std::min(selAnchor_, st.source.size());
        const size_t lo = std::min(selAnchor_, caret_);
        const size_t hi = std::max(selAnchor_, caret_);
        if (hi > lo) {
            const int textLeft = static_cast<int>(L.fieldX) + 6;
            const int x0 = CaretPixelX(fontBody_, st.source, lo, textLeft);
            const int x1 = CaretPixelX(fontBody_, st.source, hi, textLeft);
            FillRect(renderer_, x0, L.y1 + 4, x1 - x0, kFieldH - 8, kAccent);
        }
    }
    DrawTextVCenter(renderer_, fontBody_, ToUtf8(srcText), L.fieldX + 6, L.y1, kFieldH, srcCol);
    if (editable && st.sourceFocus && !st.useSnapshot) {
        const int cx = CaretPixelX(fontBody_, st.source, caret_,
                                   static_cast<int>(L.fieldX) + 6);
        FillRect(renderer_, cx, L.y1 + 4, 1, kFieldH - 8, kTextHi);
    }
    float mx = 0, my = 0;
    SDL_GetMouseState(&mx, &my);
    const bool overSrcBrowse = hit(static_cast<int>(mx), static_cast<int>(my), L.sourceBrowse);
    DrawPickerButton(renderer_, fontBody_, L.sourceBrowse, overSrcBrowse, editable);

    // ---- Destinazione row ----
    DrawTextVCenter(renderer_, fontBody_, "Destinaz (B):", L.labelX, L.y2, kFieldH, kTextLo);
    FillRect(renderer_, L.fieldX, L.y2, L.fieldW, kFieldH, kField);
    DrawRect(renderer_, L.fieldX, L.y2, L.fieldW, kFieldH, editable && st.destFocus ? kAccent : kBorder);
    if (editable && st.destFocus) {
        caret_ = std::min(caret_, st.dest.size());
        selAnchor_ = std::min(selAnchor_, st.dest.size());
        const size_t lo = std::min(selAnchor_, caret_);
        const size_t hi = std::max(selAnchor_, caret_);
        if (hi > lo) {
            const int textLeft = static_cast<int>(L.fieldX) + 6;
            const int x0 = CaretPixelX(fontBody_, st.dest, lo, textLeft);
            const int x1 = CaretPixelX(fontBody_, st.dest, hi, textLeft);
            FillRect(renderer_, x0, L.y2 + 4, x1 - x0, kFieldH - 8, kAccent);
        }
    }
    DrawTextVCenter(renderer_, fontBody_, ToUtf8(st.dest), L.fieldX + 6, L.y2, kFieldH,
                    editable ? kTextHi : kTextLo);
    if (editable && st.destFocus) {
        const int cx = CaretPixelX(fontBody_, st.dest, caret_,
                                   static_cast<int>(L.fieldX) + 6);
        FillRect(renderer_, cx, L.y2 + 4, 1, kFieldH - 8, kTextHi);
    }
    const bool overDstBrowse = hit(static_cast<int>(mx), static_cast<int>(my), L.destBrowse);
    DrawPickerButton(renderer_, fontBody_, L.destBrowse, overDstBrowse, editable);

    // ---- Back-end ----
    DrawTextVCenter(renderer_, fontBody_, "Back-end:", L.labelX, L.y3, 26, kTextLo);
    const char* beNames[3] = {"Auto", "Win32", "MFT"};
    const int br = 90;
    for (int i = 0; i < 3; ++i) {
        const int bx = kMargin + 100 + i * br;
        const SDL_FRect brc{static_cast<float>(bx), static_cast<float>(L.y3 + 2),
                            static_cast<float>(br - 12), 22.0f};
        DrawToggle(renderer_, fontBody_, beNames[i], bx, L.y3 + 2, br - 12, 22,
                   static_cast<int>(st.backend) == i,
                   hit(static_cast<int>(mx), static_cast<int>(my), brc));
    }

    // ---- Verifica (Size/Content via slider) ----
    DrawTextVCenter(renderer_, fontBody_, "Verifica:", L.labelX, L.y3b, 26, kTextLo);
    const char* patNames[3] = {"Edges", "Center", "Random"};
    // Pattern only matters for a truly partial read: at 0% (Size) and 100%
    // (full Content) the toggles are shown grayed out and ignore clicks.
    const bool patEnabled = st.verifyPercent > 0 && st.verifyPercent < 100;
    for (int i = 0; i < 3; ++i) {
        const SDL_FRect prc = VerifyPatRect(i, L.y3b + 2);
        const int px = static_cast<int>(prc.x);
        if (patEnabled) {
            DrawToggle(renderer_, fontBody_, patNames[i], px, L.y3b + 2, kVerifyPatW,
                       kVerifyPatH, static_cast<int>(st.verifyPattern) == i,
                       hit(static_cast<int>(mx), static_cast<int>(my), prc));
        } else {
            DrawToggleDisabled(renderer_, fontBody_, patNames[i], px, L.y3b + 2, kVerifyPatW,
                               kVerifyPatH);
        }
    }
    {
        const int px0 = kVerifyStepX0;
        DrawTextVCenter(renderer_, fontBody_, "Solo dimensione", px0, L.y3b, 26, kTextLo);
        const SDL_FRect minusR{static_cast<float>(kVerifyMinusX),
                               static_cast<float>(L.y3b + 2),
                               static_cast<float>(kVerifyBtnW), 22.0f};
        // Slider track with proportional fill, thumb handle and % inside.
        const int pct = std::clamp(st.verifyPercent, 0, 100);
        if (pct > 0) {
            DrawToggle(renderer_, fontBody_, "-", kVerifyMinusX, L.y3b + 2, kVerifyBtnW, 22,
                       false, hit(static_cast<int>(mx), static_cast<int>(my), minusR));
        } else {
            DrawToggleDisabled(renderer_, fontBody_, "-", kVerifyMinusX, L.y3b + 2,
                               kVerifyBtnW, 22);
        }
        FillRect(renderer_, kVerifySliderX, L.y3b + 2, kVerifySliderW, 22, kPanel);
        const int fillW = (kVerifySliderW * pct) / 100;
        if (fillW > 0) {
            FillRect(renderer_, kVerifySliderX, L.y3b + 2, fillW, 22, kAccent);
        }
        DrawRect(renderer_, kVerifySliderX, L.y3b + 2, kVerifySliderW, 22, kBorder);
        const int thumbX =
            kVerifySliderX + (kVerifySliderW * pct) / 100 - kVerifyThumbW / 2;
        FillRect(renderer_, thumbX, L.y3b + 2, kVerifyThumbW, 22, kAccentHover);
        DrawRect(renderer_, thumbX, L.y3b + 2, kVerifyThumbW, 22, kBorder);
        wchar_t pctBuf[16];
        swprintf(pctBuf, 16, L"%d%%", pct);
        DrawTextCenterIn(renderer_, fontBody_, ToUtf8(pctBuf), kVerifySliderX, L.y3b + 2,
                         kVerifySliderW, 22, kTextHi);
        const SDL_FRect plusR{static_cast<float>(kVerifyPlusX),
                              static_cast<float>(L.y3b + 2),
                              static_cast<float>(kVerifyBtnW), 22.0f};
        if (pct < 100) {
            DrawToggle(renderer_, fontBody_, "+", kVerifyPlusX, L.y3b + 2, kVerifyBtnW, 22,
                       false, hit(static_cast<int>(mx), static_cast<int>(my), plusR));
        } else {
            DrawToggleDisabled(renderer_, fontBody_, "+", kVerifyPlusX, L.y3b + 2,
                               kVerifyBtnW, 22);
        }
        DrawTextVCenter(renderer_, fontBody_, "Contenuto completo",
                        kVerifyPlusX + kVerifyBtnW + 8, L.y3b, 26, kTextLo);
    }

    // Automatic checkpoint settings. The scan freezes them at start.
    {
        const bool enabled = saveProgress_ && !running;
        const RGBA labCol = enabled ? kTextHi : kTextLo;
        const int bx = static_cast<int>(L.saveProgChk.x) + 4;
        const int by = L.yCkpt + 3;
        constexpr int box = 16;
        const int mix = static_cast<int>(mx), miy = static_cast<int>(my);
        const bool overCheck = !running && hit(mix, miy, L.saveProgChk);
        FillRect(renderer_, bx, by, box, box, running ? kCheckDisFill : kField);
        DrawRect(renderer_, bx, by, box, box,
                 overCheck ? kAccentHover : (running ? kCheckDisBorder : kBorder));
        if (saveProgress_) {
            const auto ink = running ? kTextLo : kTextHi;
            SDL_SetRenderDrawColor(renderer_, ink.r, ink.g, ink.b, ink.a);
            SDL_RenderLine(renderer_, bx + 3, by + 3, bx + box - 3, by + box - 3);
            SDL_RenderLine(renderer_, bx + 3, by + box - 3, bx + box - 3, by + 3);
        }
        DrawTextVCenter(renderer_, fontBody_, "Salva progressi", bx + box + 8,
                        L.yCkpt, kCkptCtlH, running ? kTextLo : kTextHi);
        const auto stepper = [&](int x, const char* glyph, const SDL_FRect& r) {
            const bool hov = enabled && hit(static_cast<int>(mx), static_cast<int>(my), r);
            if (enabled)
                DrawToggle(renderer_, fontBody_, glyph, x, L.yCkpt, kCkptBtnW, kCkptCtlH,
                           false, hov);
            else
                DrawToggleDisabled(renderer_, fontBody_, glyph, x, L.yCkpt, kCkptBtnW,
                                   kCkptCtlH);
        };
        const SDL_FRect rRowsMinus{static_cast<float>(kCkptRowsMinusX),
                                   static_cast<float>(L.yCkpt), static_cast<float>(kCkptBtnW),
                                   static_cast<float>(kCkptCtlH)};
        const SDL_FRect rRowsPlus{static_cast<float>(kCkptRowsPlusX),
                                  static_cast<float>(L.yCkpt), static_cast<float>(kCkptBtnW),
                                  static_cast<float>(kCkptCtlH)};
        const SDL_FRect rSecsMinus{static_cast<float>(kCkptSecsMinusX),
                                   static_cast<float>(L.yCkpt), static_cast<float>(kCkptBtnW),
                                   static_cast<float>(kCkptCtlH)};
        const SDL_FRect rSecsPlus{static_cast<float>(kCkptSecsPlusX),
                                  static_cast<float>(L.yCkpt), static_cast<float>(kCkptBtnW),
                                  static_cast<float>(kCkptCtlH)};
        stepper(kCkptRowsMinusX, "-", rRowsMinus);
        stepper(kCkptRowsPlusX, "+", rRowsPlus);
        stepper(kCkptSecsMinusX, "-", rSecsMinus);
        stepper(kCkptSecsPlusX, "+", rSecsPlus);
        const auto valueBox = [&](int x, int w, const std::string& text) {
            FillRect(renderer_, x, L.yCkpt, w, kCkptCtlH, kField);
            DrawRect(renderer_, x, L.yCkpt, w, kCkptCtlH, kBorder);
            DrawTextCenterIn(renderer_, fontBody_, text, x, L.yCkpt, w, kCkptCtlH, labCol);
        };
        valueBox(kCkptRowsValX, kCkptRowsValW,
                 st.checkpointRows == 0 ? "off" : std::to_string(st.checkpointRows) + " voci");
        valueBox(kCkptSecsValX, kCkptSecsValW,
                 st.checkpointSecs == 0 ? "off" : std::to_string(st.checkpointSecs) + " s");
        const auto& folder = L.recoveryFolderBtn;
        const int fx = static_cast<int>(folder.x), fw = static_cast<int>(folder.w);
        if (!running)
            DrawToggle(renderer_, fontBody_, "Cambia cartella…", fx, L.yCkpt, fw, kCkptCtlH,
                       false, hit(mix, miy, folder));
        else
            DrawToggleDisabled(renderer_, fontBody_, "Cambia cartella…", fx, L.yCkpt, fw,
                               kCkptCtlH);
        const auto& flush = L.flushBtn;
        const char* text = forceFlush_ ? "Forza flush: ON" : "Forza flush: OFF";
        if (st.syncRunning)
            DrawToggleDisabled(renderer_, fontBody_, text, static_cast<int>(flush.x), L.yCkpt,
                               static_cast<int>(flush.w), kCkptCtlH);
        else
            DrawToggle(renderer_, fontBody_, text, static_cast<int>(flush.x), L.yCkpt,
                       static_cast<int>(flush.w), kCkptCtlH, forceFlush_, hit(mix, miy, flush));
    }

    // Hash worker count, display only: live while hashing, last run otherwise.
    // (Manual thread selection was removed from the GUI; Auto + CLI remain.)
    {
        std::wstring thrInfo;
        if (running) {
            if (progress.phase == ScanPhase::Hashing) {
                if (progress.threads > 0) {
                    thrInfo = L"→ " + std::to_wstring(progress.threads) + L" thread hash";
                } else {
                    thrInfo = L"(hashing in avvio...)";
                }
            }
        } else if (st.resultsReady) {
            thrInfo = L"→ " + std::to_wstring(threadCountUsed) + L" thread hash";
        }
        if (!thrInfo.empty()) {
            DrawText(renderer_, fontBody_, ToUtf8(thrInfo),
                     static_cast<int>(L.syncBtn.x + L.syncBtn.w + 8), L.y5 + 4, kTextLo);
        }
    }

    // ---- Button AVVIA / PAUSA / INTERROMPI ----
    const bool stoppable = running || st.syncRunning || st.verifyRunning;
    const bool overStart = hit(static_cast<int>(mx), static_cast<int>(my), L.startBtn);
    const RGBA startFill = st.pauseSaving ? kPanel
        : stoppable && !st.canPause ? (overStart ? kBadHover : kBad)
                                   : (overStart ? kAccentHover : kAccent);
    FillRect(renderer_, static_cast<int>(L.startBtn.x), static_cast<int>(L.startBtn.y),
             static_cast<int>(L.startBtn.w), static_cast<int>(L.startBtn.h), startFill);
    DrawRect(renderer_, static_cast<int>(L.startBtn.x), static_cast<int>(L.startBtn.y),
             static_cast<int>(L.startBtn.w), static_cast<int>(L.startBtn.h), kBorder);
    const char* startLabel = st.pauseSaving ? "SALVATAGGIO"
        : st.canPause ? "PAUSA" : stoppable ? "INTERROMPI" : "AVVIA";
    DrawTextCenterIn(renderer_, fontBold_, startLabel,
                     static_cast<int>(L.startBtn.x), static_cast<int>(L.startBtn.y),
                     static_cast<int>(L.startBtn.w), static_cast<int>(L.startBtn.h), kTextHi);
    const bool overSnap = editable && hit(static_cast<int>(mx), static_cast<int>(my), L.snapBtn);
    const bool overExport =
        !running && !st.verifyRunning && !st.syncRunning &&
        hit(static_cast<int>(mx), static_cast<int>(my), L.exportBtn);
    FillRect(renderer_, static_cast<int>(L.snapBtn.x), static_cast<int>(L.snapBtn.y),
             static_cast<int>(L.snapBtn.w), static_cast<int>(L.snapBtn.h),
             overSnap ? kAccentHover : kPanel);
    DrawRect(renderer_, static_cast<int>(L.snapBtn.x), static_cast<int>(L.snapBtn.y),
             static_cast<int>(L.snapBtn.w), static_cast<int>(L.snapBtn.h), kBorder);
    DrawTextCenterIn(renderer_, fontBold_, "SNAPSHOT",
                     static_cast<int>(L.snapBtn.x), static_cast<int>(L.snapBtn.y),
                     static_cast<int>(L.snapBtn.w), static_cast<int>(L.snapBtn.h), editable ? kTextHi : kTextLo);
    FillRect(renderer_, static_cast<int>(L.exportBtn.x), static_cast<int>(L.exportBtn.y),
             static_cast<int>(L.exportBtn.w), static_cast<int>(L.exportBtn.h),
             overExport ? kAccentHover : kPanel);
    DrawRect(renderer_, static_cast<int>(L.exportBtn.x), static_cast<int>(L.exportBtn.y),
             static_cast<int>(L.exportBtn.w), static_cast<int>(L.exportBtn.h), kBorder);
    DrawTextCenterIn(renderer_, fontBold_, "ESPORTA CSV",
                     static_cast<int>(L.exportBtn.x), static_cast<int>(L.exportBtn.y),
                     static_cast<int>(L.exportBtn.w), static_cast<int>(L.exportBtn.h), kTextHi);

    // ---- Button CARICA SNAP. (offline comparison) ----
    const bool overCarica = editable && hit(static_cast<int>(mx), static_cast<int>(my), L.caricaBtn);
    FillRect(renderer_, static_cast<int>(L.caricaBtn.x), static_cast<int>(L.caricaBtn.y),
             static_cast<int>(L.caricaBtn.w), static_cast<int>(L.caricaBtn.h),
             overCarica ? kAccentHover : (st.useSnapshot ? kAccent : kPanel));
    DrawRect(renderer_, static_cast<int>(L.caricaBtn.x), static_cast<int>(L.caricaBtn.y),
             static_cast<int>(L.caricaBtn.w), static_cast<int>(L.caricaBtn.h), kBorder);
    {
        std::wstring carLab = st.useSnapshot ? BaseName(st.snapshotFile) : L"CARICA SNAP.";
        if (carLab.size() > 14) carLab = L"..." + carLab.substr(carLab.size() - 11);
        DrawTextCenterIn(renderer_, fontBold_, ToUtf8(carLab),
                         static_cast<int>(L.caricaBtn.x), static_cast<int>(L.caricaBtn.y),
                         static_cast<int>(L.caricaBtn.w), static_cast<int>(L.caricaBtn.h),
                         editable ? kTextHi : kTextLo);
    }

    // ---- Button RIPRENDI ----
    const bool overResume = editable && hit(static_cast<int>(mx), static_cast<int>(my),
                                            L.resumeBtn);
    FillRect(renderer_, static_cast<int>(L.resumeBtn.x), static_cast<int>(L.resumeBtn.y),
             static_cast<int>(L.resumeBtn.w), static_cast<int>(L.resumeBtn.h),
             overResume ? kAccentHover : (st.useResume ? kAccent : kPanel));
    DrawRect(renderer_, static_cast<int>(L.resumeBtn.x), static_cast<int>(L.resumeBtn.y),
             static_cast<int>(L.resumeBtn.w), static_cast<int>(L.resumeBtn.h), kBorder);
    DrawTextCenterIn(renderer_, fontBold_, "RIPRENDI",
                     static_cast<int>(L.resumeBtn.x), static_cast<int>(L.resumeBtn.y),
                     static_cast<int>(L.resumeBtn.w), static_cast<int>(L.resumeBtn.h), editable ? kTextHi : kTextLo);

    // ---- Button SINCRONIZZA (global A -> B sync; idle with results only) ----
    const bool syncIdle = GroupSyncBlock(st) == SyncBlock::None &&
                          uiResults_.enumerationComplete && !st.checkpointAborted;
    const bool overSync =
        syncIdle && hit(static_cast<int>(mx), static_cast<int>(my), L.syncBtn);
    FillRect(renderer_, static_cast<int>(L.syncBtn.x), static_cast<int>(L.syncBtn.y),
             static_cast<int>(L.syncBtn.w), static_cast<int>(L.syncBtn.h),
             overSync ? kAccentHover : (st.syncRunning ? kAccent : kPanel));
    DrawRect(renderer_, static_cast<int>(L.syncBtn.x), static_cast<int>(L.syncBtn.y),
             static_cast<int>(L.syncBtn.w), static_cast<int>(L.syncBtn.h), kBorder);
    DrawTextCenterIn(renderer_, fontBold_, "SINCRONIZZA",
                     static_cast<int>(L.syncBtn.x), static_cast<int>(L.syncBtn.y),
                     static_cast<int>(L.syncBtn.w), static_cast<int>(L.syncBtn.h), syncIdle ? kTextHi : kTextLo);

    // ---- Status ----
    std::wstring status = L"Pronto. Specificare sorgente e destinazione.";
    // Scan, verify and sync never run together (every entry point refuses
    // the others), so the three states are exclusive here.
    if (st.pauseSaving) {
        status = L"Salvataggio dei progressi in corso…";
    } else if (st.syncRunning) {
        std::wstring shortC = st.syncCurrent;
        if (shortC.size() > 60) shortC = L"..." + shortC.substr(shortC.size() - 57);
        status = L"Sincronizzazione " + std::to_wstring(st.syncDone) + L"/" +
                 std::to_wstring(st.syncTotal) + L"  [" + shortC + L"]";
    } else if (st.verifyRunning) {
        std::wstring shortP = st.verifyPath;
        if (shortP.size() > 60) shortP = L"..." + shortP.substr(shortP.size() - 57);
        status = L"Riscansione " + std::to_wstring(st.verifyDone) + L"/" +
                 std::to_wstring(st.verifyTotal) + L"  [" + shortP + L"]";
    } else if (running) {
        switch (progress.phase) {
            case ScanPhase::EnumerateSource:
                status = L"Enumerazione sorgente...  (file: " + std::to_wstring(progress.files) +
                         L", dir: " + std::to_wstring(progress.dirs) + L")";
                break;
            case ScanPhase::CompareDestination:
                status = L"Enumerazione destinazione e confronto...  (voci: " +
                         std::to_wstring(progress.files) + L")";
                break;
            case ScanPhase::Hashing:
                status = L"Verifica contenuti...  (file: " +
                         std::to_wstring(progress.files) + L"/" +
                         std::to_wstring(progress.dirs) + L")";
                break;
            default: break;
        }
        if (!progress.currentPath.empty()) {
            std::wstring shortP = progress.currentPath;
            if (shortP.size() > 60) shortP = L"..." + shortP.substr(shortP.size() - 57);
            status += L"  [" + shortP + L"]";
        }
        if (runStarted_) {
            const double elapsed = (SDL_GetTicks() - runStartTicks_) / 1000.0;
            footerMetrics = L"Tempo: " + FormatHms(elapsed);
            const uint64_t items = progress.files + progress.dirs;
            if (items > 0) {
                footerMetrics += L"   Velocita: " + FormatRateCountW(items, elapsed);
            }
            if (lastLiveBytes_ > 0) {
                footerMetrics += L"   " + FormatRateW(lastLiveBytes_, elapsed);
            }
        }
    } else if (st.paused) {
        status = L"Scansione in pausa. Premi RIPRENDI per continuare.";
    } else if (st.checkpointAborted) {
        status = L"Scansione interrotta per errore di checkpoint.";
    } else if (st.resultsReady && st.cancelled) {
        status = L"Scansione interrotta dall'utente.";
    } else if (st.resultsReady && st.snapshotCapture && !st.snapshotWritten) {
        status = L"Creazione snapshot fallita.";
    } else if (st.resultsReady && (!st.sourceOk || !st.destinationOk ||
                                   !uiResults_.enumerationComplete)) {
        // A side failed or was only partially scanned: the run is NOT complete,
        // so it must never be presented as a successful comparison.
        status = L"Scansione incompleta: una o entrambe le radici non sono state "
                 L"scandite completamente.";
    } else if (st.resultsReady) {
        status = L"Scansione completata.";
        if (st.lastSecondsTotal > 0.0) {
            footerMetrics = L"Tempo totale: " + FormatHms(st.lastSecondsTotal);
            footerMetrics += L"   Velocita: " +
                             FormatRateW(uiResults_.stats.bytesSource, st.lastSecondsTotal);
            footerMetrics += L"   " +
                             FormatRateCountW(uiResults_.stats.sourceFiles,
                                              st.lastSecondsTotal);
        }
        if (st.lastUsedSession && st.lastSessionTotalMillis > 0)
            footerMetrics += L"   Cumulato: " + FormatHms(st.lastSessionTotalMillis / 1000.0);
    }
    // Run-level partial banner (like the offline note above): percent and
    // pattern EFFECTIVELY used, shown only when the read was really partial.
    if (st.resultsReady && !st.paused && !st.checkpointAborted &&
        st.verify.percentEffective < 100) {
        status += L"   —  Verifica parziale " +
                  std::to_wstring(st.verify.percentEffective) + L"% (" +
                  VerifyPatternName(st.verify.pattern) + L")" +
                  (st.verify.patternRandom ? L" [casuale]" : L"") +
                  L": IDENTICO_PARZIALE puo differire nelle parti non lette.";
    }
    // Armed session/resume indicators while idle (post-run outcomes already
    // arrive through statusNote from the orchestrator).
    if (!running && !st.verifyRunning && !st.paused && st.useResume)
        status += L"   —  Ripresa da " + BaseName(st.resumeFile) + L".";
    if (!statusNote.empty() && (!running || statusNote != st.checkpointWarning)) {
        if (st.checkpointAborted) status = statusNote;
        else if (st.paused) status = statusNote + L" — Premi RIPRENDI per continuare.";
        else status += (status == L"Pronto. Specificare sorgente e destinazione." ? L"" : L"   —  ") +
                       statusNote;
    }
    if (!localNote_.empty()) {
        status += (status == L"Pronto. Specificare sorgente e destinazione." ? L"" : L"   —  ") +
                  localNote_;
    }
    const bool checkpointError = !st.checkpointWarning.empty();
    const bool inputsChanged = st.resultsReady && !st.inputsMatchResults && !st.busy();
    if (inputsChanged)
        status = L"Risultati precedenti. Ripristina i percorsi o avvia un nuovo confronto. " + status;
    if (checkpointError && running) status = st.checkpointWarning + L" — " + status;
    DrawText(renderer_, fontBody_, ToUtf8(status), kMargin, L.y6,
             checkpointError || inputsChanged ? kWarn : kTextHi);

    // ---- Standby-after-run checkbox (footer row above counters, right end) ----
    {
        const SDL_FRect sb = StandbyRect(winW_, L.metricsY);
        const bool overStandby =
            hit(static_cast<int>(mx), static_cast<int>(my), sb);
        const int bx = static_cast<int>(sb.x) + 8;
        const int by = L.metricsY + 3;
        constexpr int kBox = 16;
        FillRect(renderer_, bx, by, kBox, kBox, kField);
        DrawRect(renderer_, bx, by, kBox, kBox, overStandby ? kAccentHover : kBorder);
        if (standby_.enabled()) {
            SDL_SetRenderDrawColor(renderer_, kTextHi.r, kTextHi.g, kTextHi.b,
                                   kTextHi.a);
            SDL_RenderLine(renderer_, static_cast<float>(bx + 3), static_cast<float>(by + 3),
                           static_cast<float>(bx + kBox - 3),
                           static_cast<float>(by + kBox - 3));
            SDL_RenderLine(renderer_, static_cast<float>(bx + 3),
                           static_cast<float>(by + kBox - 3),
                           static_cast<float>(bx + kBox - 3), static_cast<float>(by + 3));
        }
        DrawTextVCenter(renderer_, fontBody_, "Standby alla fine", bx + kBox + 8, L.metricsY,
                        22, kTextHi);
    }


    // ---- Progress bar ----
    const int barW = winW_ - 2 * kMargin;
    FillRect(renderer_, kMargin, L.y7, barW, 14, kPanel);
    DrawRect(renderer_, kMargin, L.y7, barW, 14, kBorder);
    if (st.syncRunning || st.verifyRunning) {
        const size_t done = st.syncRunning ? st.syncDone : st.verifyDone;
        const size_t total = st.syncRunning ? st.syncTotal : st.verifyTotal;
        const int fillW = static_cast<int>(barW * done / std::max<size_t>(total, 1));
        FillRect(renderer_, kMargin, L.y7 + 1, std::max(0, fillW - 2), 12, kAccent);
    } else if (running) {
        const Uint64 ticks = SDL_GetTicks();
        const float frac = (ticks % 2000) / 2000.0f;
        const int seg = static_cast<int>(barW * 0.25f);
        const int x = kMargin + static_cast<int>(frac * (barW - seg));
        FillRect(renderer_, x, L.y7 + 1, seg, 12, kAccent);
    } else if (st.resultsReady && !st.cancelled && !st.paused) {
        FillRect(renderer_, kMargin, L.y7 + 1, barW, 12, kOk);
    }

    // ---- Filters ----
    const char* filterNames[8] = {"Tutti", "Identici", "Mancanti", "Extra",
                                  "Dimensione", "Contenuto", "Errori", "Tempistiche"};
    const int fr = 92;
    for (int i = 0; i < 8; ++i) {
        const int fx = kMargin + i * fr;
        const SDL_FRect frc{static_cast<float>(fx), static_cast<float>(L.y8),
                            static_cast<float>(fr - 8), 26.0f};
        DrawToggle(renderer_, fontBody_, filterNames[i], fx, L.y8, fr - 8, 26,
                   filter_ == static_cast<uint8_t>(i),
                   hit(static_cast<int>(mx), static_cast<int>(my), frc));
    }

    // ---- Selection / group-action bar ----
    {
        // Selection is locked while a scan runs.
        const bool selEnabled = !st.running;
        const bool listSelectable = filter_ != kFilterTimings &&
                                    filter_ != kFilterIdentical &&
                                    !filteredCache_.empty();
        const bool allSel = listSelectable && AllVisibleRowsSelected();
        const bool someSel = listSelectable && AnyVisibleRowSelected();
        const bool anySel = !rowSel_.selected().empty();
        const int mix = static_cast<int>(mx), miy = static_cast<int>(my);

        // "Select all visible" checkbox (tri-state: all / some / none).
        const int bx = static_cast<int>(L.selAllBtn.x) + 4;
        const int by = L.yBar + 4;
        constexpr int kBox = 16;
        if (selEnabled) {
            FillRect(renderer_, bx, by, kBox, kBox, kField);
            DrawRect(renderer_, bx, by, kBox, kBox,
                     hit(mix, miy, L.selAllBtn) && listSelectable ? kAccentHover : kBorder);
        } else {
            // M6: locked during a scan: faded well/edge, no hover accent.
            FillRect(renderer_, bx, by, kBox, kBox, kCheckDisFill);
            DrawRect(renderer_, bx, by, kBox, kBox, kCheckDisBorder);
        }
        const RGBA selMark = selEnabled ? kTextHi : kTextLo;
        SDL_SetRenderDrawColor(renderer_, selMark.r, selMark.g, selMark.b, selMark.a);
        if (allSel) {
            SDL_RenderLine(renderer_, static_cast<float>(bx + 3),
                           static_cast<float>(by + 3),
                           static_cast<float>(bx + kBox - 3),
                           static_cast<float>(by + kBox - 3));
            SDL_RenderLine(renderer_, static_cast<float>(bx + 3),
                           static_cast<float>(by + kBox - 3),
                           static_cast<float>(bx + kBox - 3),
                           static_cast<float>(by + 3));
        } else if (someSel) {
            SDL_RenderLine(renderer_, static_cast<float>(bx + 3),
                           static_cast<float>(by + kBox / 2),
                           static_cast<float>(bx + kBox - 3),
                           static_cast<float>(by + kBox / 2));
        }
        DrawTextVCenter(renderer_, fontBody_, "Seleziona visibili", bx + kBox + 8,
                        L.yBar, 24, selEnabled && listSelectable ? kTextHi : kTextLo);

        if (anySel && selEnabled) {
            DrawToggle(renderer_, fontBody_, "Deseleziona",
                       static_cast<int>(L.selNoneBtn.x),
                       static_cast<int>(L.selNoneBtn.y),
                       static_cast<int>(L.selNoneBtn.w),
                       static_cast<int>(L.selNoneBtn.h), false,
                       hit(mix, miy, L.selNoneBtn));
        } else {
            DrawToggleDisabled(renderer_, fontBody_, "Deseleziona",
                               static_cast<int>(L.selNoneBtn.x),
                               static_cast<int>(L.selNoneBtn.y),
                               static_cast<int>(L.selNoneBtn.w),
                               static_cast<int>(L.selNoneBtn.h));
        }

        const int countX = static_cast<int>(L.selNoneBtn.x + L.selNoneBtn.w) + 14;
        if (countX + 120 < static_cast<int>(L.selectionActionsBtn.x)) {
            DrawTextVCenter(renderer_, fontBody_,
                            std::to_string(rowSel_.selected().size()) + " selezionati",
                            countX, L.yBar, 24, kTextLo);
        }

        const SDL_FRect& actions = L.selectionActionsBtn;
        const char* label = "Azioni sui selezionati";
        const int x = static_cast<int>(actions.x), y = static_cast<int>(actions.y);
        const int w = static_cast<int>(actions.w), h = static_cast<int>(actions.h);
        if (anySel && GroupSyncBlock(st) != SyncBlock::Busy) {
            DrawToggle(renderer_, fontBody_, label, x, y, w, h, false, hit(mix, miy, actions));
        } else {
            DrawToggleDisabled(renderer_, fontBody_, label, x, y, w, h);
        }
    }

    // ---- Results list / Tempistiche view ----
    if (filter_ == kFilterTimings) {
        DrawTimings(L.yList, L.listBottom, st);
    } else {
        // M6: row checkboxes lock (disabled look) while a scan runs.
        DrawResultsList(L.yList, L.listBottom, !st.running);
    }
    DrawSummary(L.summaryY, st.hashingErrors);
    // Tempo/Velocita share the counters row, right-aligned. Drawn after the
    // counters so they stay readable if the two ever meet in the middle.
    if (!footerMetrics.empty()) {
        DrawTextRight(renderer_, fontBody_, ToUtf8(footerMetrics), winW_ - kMargin, L.summaryY,
                      kTextLo);
    }
    // ---- Hover tooltips (action-button row) ----
    // Id-per-control hover tracking with a 450 ms show delay. While that
    // delay window is open tipPending_ keeps the run loop repainting so the
    // tooltip appears even with a perfectly still mouse; the busy repaint is
    // bounded to the window itself (once shown or abandoned it stops).
    {
        // M4: with the cursor outside the window (leave/focus lost) no
        // control can be hovered: force hoverId = 0.
        const int hoverId =
            mouseInside_ ? TipControlIdAt(L, static_cast<int>(mx), static_cast<int>(my)) : 0;

        const Uint64 now = SDL_GetTicks();
        if (hoverId != tipHoverId_) {
            tipHoverId_ = hoverId;
            tipEnterTicks_ = now;
            // M4: the hover target changed: any click suppression ends.
            tipSuppressedId_ = 0;
        }
        constexpr Uint64 kTipDelayMs = 450;
        // M4: after a left click on a control its tooltip stays hidden until
        // the hover target changes.
        const bool tipSuppressed = tipHoverId_ != 0 && tipHoverId_ == tipSuppressedId_;
        const bool tipShown =
            !tipSuppressed && tipHoverId_ != 0 && now - tipEnterTicks_ >= kTipDelayMs;
        tipPending_ = !tipSuppressed && tipHoverId_ != 0 && !tipShown;
        if (tipShown) {
            std::string tipText;
            switch (tipHoverId_) {
                case 1:
                    tipText = st.pauseSaving ? "Attendi il completamento del salvataggio."
                              : st.canPause ? "Scegli se salvare i progressi o interrompere la scansione."
                              : stoppable
                                  ? "Ferma l'operazione in corso."
                                  : "Avvia una nuova scansione A vs B.";
                    break;
                case 2:
                    tipText = saveProgress_
                        ? "Checkpoint automatici attivi. Con entrambe le soglie su off si salva solo alla fine."
                        : "Checkpoint automatici disattivati. Pausa e salva resta disponibile.";
                    if (saveProgress_ && !st.activeRecoveryBase.empty() &&
                        (st.checkpointRows > 0 || st.checkpointSecs > 0)) {
                        tipText = "Checkpoint di questa scansione: " +
                                  ToUtf8(session::ContextPath(st.activeRecoveryBase));
                    }
                    break;
                case 3:
                    tipText = "Salva un indice della sorgente (.bin), ricaricabile dopo per "
                              "il confronto offline. Le sessioni di ripresa usano .bvss e .bvj.";
                    break;
                case 4:
                    tipText = "Esporta la lista dei risultati in CSV (apribile in Excel).";
                    break;
                case 5:
                    tipText = "Confronta A con uno snapshot salvato invece della cartella "
                              "live (modalità offline); riclicca per scaricarlo.";
                    break;
                case 6:
                    tipText = st.useResume
                        ? "Riprendi da " + ToUtf8(BaseName(st.resumeFile)) +
                          ". Click destro: scegli un altro file o annulla la ripresa."
                        : "Scegli un file di sessione da riprendere.";
                    break;
                case 7:
                    tipText = "Rende B identico ad A per tutti i risultati (copia i "
                              "mancanti, elimina gli extra, sostituisce i differenti).";
                    break;
                case 8:
                    tipText = "Cartella dei checkpoint automatici: " + ToUtf8(recoveryFolder_);
                    break;
                case 9:
                    tipText = "Durante la sincronizzazione, chiede a Windows di confermare la scrittura "
                              "di ogni copia prima della rinomina. Può rallentare la copia di molti file.";
                    break;
            }
            DrawTooltip(renderer_, fontBody_, tipText, static_cast<int>(mx),
                        static_cast<int>(my), winW_, winH_);
        }
    }

    DrawContextMenu();

    SDL_RenderPresent(renderer_);
}

void AppUI::DrawTimings(int yList, int listBottom, const bv::ScanOrchestrator::UiSnapshot& st) {
    const bool running = st.running;
    float tmx = 0, tmy = 0;
    SDL_GetMouseState(&tmx, &tmy);
    const int tix = static_cast<int>(tmx), tiy = static_cast<int>(tmy);
    // A/B side selector (same geometry as the click handler in OnMouseDown).
    const SDL_FRect arc{static_cast<float>(kMargin), static_cast<float>(yList),
                        static_cast<float>(kTimingSideW), static_cast<float>(kTimingSideH)};
    const SDL_FRect brc{static_cast<float>(kMargin + kTimingSideW + kTimingSideGap),
                        static_cast<float>(yList),
                        static_cast<float>(kTimingSideW), static_cast<float>(kTimingSideH)};
    DrawToggle(renderer_, fontBody_, "A", kMargin, yList, kTimingSideW, kTimingSideH,
               timingSide_ == 0, hit(tix, tiy, arc));
    DrawToggle(renderer_, fontBody_, "B", kMargin + kTimingSideW + kTimingSideGap, yList,
               kTimingSideW, kTimingSideH, timingSide_ == 1, hit(tix, tiy, brc));
    int y = yList + kTimingSideH + 8;
    const int areaW = winW_ - 2 * kMargin;

    // Right-aligned text, vertically centred in a kTimingLineH box.
    const auto drawRightVCenter = [&](const std::string& s, int rightX, int yy, RGBA c) {
        SDL_Color col{c.r, c.g, c.b, c.a};
        int tw = 0, th = 0;
        SDL_Texture* t = TextTextureCached(renderer_, fontBody_, s, col, tw, th);
        if (!t) return;
        SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
        const SDL_FRect d{static_cast<float>(rightX - tw),
                          static_cast<float>(yy + (kTimingLineH - th) / 2),
                          static_cast<float>(tw), static_cast<float>(th)};
        SDL_RenderTexture(renderer_, t, nullptr, &d);
    };

    if (!running && !resultsReadySeen_) {
        DrawText(renderer_, fontBody_, "Avvia una scansione per vedere le tempistiche.",
                 kMargin, y, kTextLo);
        return;
    }

    // ---- Live MatchTable gauges (per-frame progress, both sides) ----
    // Currently-unmatched entries per side, observed peaks, and the throttle
    // threshold as a tick when it fits the dynamic scale. The scale ratchets
    // on the run peaks, so it never oscillates while values fluctuate. The
    // threshold stays conceptually separate: it is only a tick, never the
    // scale itself.
    const ScanProgress& mp = st.progress;
    DrawText(renderer_, fontBold_, "MatchTable live", kMargin, y + 1, kTextHi);
    const uint64_t peakMax = std::max(
        {mp.matchPeakA, mp.matchPeakB, mp.matchPendingA, mp.matchPendingB});
    const uint64_t scale = NiceCeil(peakMax);
    drawRightVCenter("scala 0-" + Group(scale), kMargin + areaW - 8, y, kTextLo);
    y += kTimingLineH;
    const auto drawBar = [&](const char* label, uint64_t val, uint64_t peak, int yy) {
        DrawTextVCenter(renderer_, fontBody_, label, kMargin, yy, kTimingLineH, kTextHi);
        const int barX = kMargin + 24;
        const int numW = 230;
        const int barW = std::max(40, areaW - 24 - numW - 16);
        const int barH = 12;
        const int barY = yy + (kTimingLineH - barH) / 2;
        FillRect(renderer_, barX, barY, barW, barH, kPanel);
        DrawRect(renderer_, barX, barY, barW, barH, kBorder);
        const double frac = scale > 0 ? std::min(1.0, static_cast<double>(val) /
                                                       static_cast<double>(scale))
                                      : 0.0;
        if (frac > 0.0) {
            FillRect(renderer_, barX + 1, barY + 1,
                     std::max(1, static_cast<int>(frac * static_cast<double>(barW - 2))),
                     barH - 2, kAccent);
        }
        if (mp.matchHighWater > 0 && mp.matchHighWater <= scale) {
            const int tx = barX + static_cast<int>(static_cast<double>(barW) *
                                                   static_cast<double>(mp.matchHighWater) /
                                                   static_cast<double>(scale));
            FillRect(renderer_, tx - 1, barY - 2, 2, barH + 4, kBad);
        }
        drawRightVCenter(Group(val) + " (picco " + Group(peak) + ")", kMargin + areaW - 8,
                         yy, kTextHi);
    };
    drawBar("A", mp.matchPendingA, mp.matchPeakA, y);
    y += kTimingLineH;
    drawBar("B", mp.matchPendingB, mp.matchPeakB, y);
    y += kTimingLineH;
    DrawText(renderer_, fontBody_,
             "Totale A+B: " + Group(mp.matchPendingA + mp.matchPendingB) + " (picco " +
                 Group(mp.matchPeakTotal) + ")",
             kMargin, y + 1, kTextHi);
    y += kTimingLineH;
    std::string bp = mp.throttleParked > 0 ? "Backpressure: attivo, "
                                           : "Backpressure: non attivo, ";
    bp += "interventi " + Group(mp.throttleEngagements);
    bp += ", attesa totale " + ToUtf8(FormatSecW(profiling::QpcToSeconds(mp.throttleWaitTicks)));
    bp += ", max " + ToUtf8(FormatSecW(profiling::QpcToSeconds(mp.throttleMaxWaitTicks)));
    bp += ", soglia ";
    if (mp.matchHighWater == 0) {
        bp += "n/d";
    } else {
        bp += Group(mp.matchHighWater);
        if (mp.matchHighWater > scale) bp += " (oltre scala)";
    }
    DrawText(renderer_, fontBody_, bp, kMargin, y + 1, kTextLo);
    y += kTimingLineH + 6;

    if (running && !resultsReadySeen_) {
        DrawText(renderer_, fontBody_, "Scansione in corso...", kMargin, y, kTextLo);
        return;
    }
    DrawText(renderer_, fontBody_, "Hash cache hit: " + Group(uiHashCacheHits_),
             kMargin, y, kTextLo);
    y += kTimingLineH + 6;

    // Offline side A comes from the snapshot index, never from a live
    // filesystem: explain instead of showing empty tables. Side B is normal.
    if (timingSide_ == 0 && resultsOffline_) {
        DrawText(renderer_, fontBody_,
                 "Nessun dato di tempistica disponibile: il lato A proviene dallo snapshot.",
                 kMargin, y, kTextLo);
        return;
    }

    const std::vector<profiling::DirEntry>& list =
        timingSide_ == 0 ? uiDirTiming_.listA : uiDirTiming_.listB;
    const std::vector<profiling::DirEntry>& walk =
        timingSide_ == 0 ? uiDirTiming_.walkA : uiDirTiming_.walkB;
    const std::vector<profiling::DirEntry>& hash =
        timingSide_ == 0 ? uiDirTiming_.hashA : uiDirTiming_.hashB;
    if (list.empty() && walk.empty() && hash.empty()) {
        DrawText(renderer_, fontBody_, "Nessun dato di tempistica per questo run.",
                 kMargin, y, kTextLo);
        return;
    }

    // Display-only line model: titles, headers, notes and rows as uniform
    // lines. Built per frame from the already-ordered report vectors (no
    // re-sorting, no aggregation here); at most a few dozen lines.
    struct TLine {
        int kind = 0; // 0 title, 1 header, 2 row, 3 note
        const char* text = "";   // title/header/note (UTF-8 literal)
        const char* right = "";  // header right label
        const profiling::DirEntry* entry = nullptr; // rows only
    };
    std::vector<TLine> left;
    std::vector<TLine> right;
    if (!list.empty()) {
        left.push_back({0, "Enumerazione directory (Listato)"});
        left.push_back({1, "Directory", "Tempo"});
        for (const auto& e : list) left.push_back({2, "", "", &e});
    }
    if (!walk.empty()) {
        left.push_back({0, "Enumerazione directory (Walk MFT)"});
        left.push_back({1, "Directory", "Tempo"});
        for (const auto& e : walk) left.push_back({2, "", "", &e});
    }
    if (left.empty()) {
        left.push_back({3, "(nessuna enumerazione cronometrata)"});
    }
    right.push_back({0, "Hash directory"});
    // The hash column is estimate-ordered (bounded aggregation), never
    // presented as an exact top-N: same wording as CLI/README.
    right.push_back({3, "Top-N stimata (aggregazione bounded)"});
    if (!hash.empty()) {
        right.push_back({1, "Directory", "Tempo hash"});
        for (const auto& e : hash) right.push_back({2, "", "", &e});
    } else {
        right.push_back({3, "(nessun dato hash: run senza verifica contenuti)"});
    }

    const bool sideBySide = winW_ >= 720;
    const int panelsTop = y;
    const int panelsH = std::max(kTimingLineH, listBottom - y);
    const int visibleLines = std::max(1, panelsH / kTimingLineH);
    const size_t maxLines = sideBySide ? std::max(left.size(), right.size())
                                       : left.size() + right.size();
    timingScroll_ = std::clamp(timingScroll_, 0,
                               std::max(0, static_cast<int>(maxLines) - visibleLines));

    // Display-only path fit: truncate (never alter the stored data). The walk
    // root itself is keyed "" like ScanError::path; show it as "(radice)".
    const auto fitDir = [&](const std::wstring& d, int colW) {
        std::wstring s = d.empty() ? L"(radice)" : d;
        const size_t budget = static_cast<size_t>(std::max(10, (colW - 116) / 7));
        if (s.size() > budget) s = s.substr(0, budget - 3) + L"...";
        return ToUtf8(s);
    };
    const auto drawLine = [&](int x, int w, const TLine& ln, int yy) {
        if (ln.kind == 0) {
            DrawText(renderer_, fontBold_, ln.text, x + 8, yy + 1, kTextHi);
        } else if (ln.kind == 1) {
            DrawTextVCenter(renderer_, fontBody_, ln.text, x + 8, yy, kTimingLineH, kTextLo);
            drawRightVCenter(ln.right, x + w - 8, yy, kTextLo);
        } else if (ln.kind == 3) {
            DrawTextVCenter(renderer_, fontBody_, ln.text, x + 8, yy, kTimingLineH, kTextLo);
        } else {
            DrawTextVCenter(renderer_, fontBody_, fitDir(ln.entry->dir, w), x + 8, yy,
                            kTimingLineH, kTextHi);
            drawRightVCenter(ToUtf8(FormatSecW(ln.entry->seconds)), x + w - 8, yy, kTextHi);
        }
    };

    if (sideBySide) {
        const int lw = (areaW - 8) / 2;
        const int lx = kMargin;
        const int rx = lx + lw + 8;
        const int rw = areaW - lw - 8;
        const SDL_Rect clip{lx, panelsTop, lw + 8 + rw, panelsH};
        SDL_SetRenderClipRect(renderer_, &clip);
        FillRect(renderer_, lx, panelsTop, lw, panelsH, kField);
        DrawRect(renderer_, lx, panelsTop, lw, panelsH, kBorder);
        FillRect(renderer_, rx, panelsTop, rw, panelsH, kField);
        DrawRect(renderer_, rx, panelsTop, rw, panelsH, kBorder);
        for (int i = 0; i < visibleLines; ++i) {
            const size_t li = static_cast<size_t>(timingScroll_) + static_cast<size_t>(i);
            const int yy = panelsTop + i * kTimingLineH;
            if (li < left.size()) drawLine(lx, lw, left[li], yy);
            if (li < right.size()) drawLine(rx, rw, right[li], yy);
        }
        SDL_SetRenderClipRect(renderer_, nullptr);
    } else {
        const SDL_Rect clip{kMargin, panelsTop, areaW, panelsH};
        SDL_SetRenderClipRect(renderer_, &clip);
        FillRect(renderer_, kMargin, panelsTop, areaW, panelsH, kField);
        DrawRect(renderer_, kMargin, panelsTop, areaW, panelsH, kBorder);
        for (int i = 0; i < visibleLines; ++i) {
            const size_t li = static_cast<size_t>(timingScroll_) + static_cast<size_t>(i);
            const int yy = panelsTop + i * kTimingLineH;
            if (li < left.size()) {
                drawLine(kMargin, areaW, left[li], yy);
            } else if (li - left.size() < right.size()) {
                drawLine(kMargin, areaW, right[li - left.size()], yy);
            } else {
                break;
            }
        }
        SDL_SetRenderClipRect(renderer_, nullptr);
    }
}

void AppUI::DrawResultsList(int yList, int listBottom, bool selectionEnabled) {
    const int listTop = yList;
    const int areaH = listBottom - listTop;
    const int visible = listgeo::VisibleRows(areaH);
    if (visible <= 0) return;

    if (filter_ == kFilterIdentical) {
        const Stats& st = uiResults_.stats;
        const std::string msg =
            "File identici: " + Group(st.identicalFiles) +
            "  (conteggio; le voci identiche non vengono elencate singolarmente)";
        DrawText(renderer_, fontBody_, msg, kMargin, listTop + kRowH / 2, kOk);
        return;
    }

    const auto& rows = filteredCache_;
    const int maxScroll = listgeo::MaxScroll(static_cast<int>(rows.size()), visible);
    scroll_ = listgeo::ClampScroll(scroll_, maxScroll);

    const int cw = winW_ - 2 * kMargin - 12;
    const int ch = listBottom - listTop;
    const SDL_Rect clip{kMargin, listTop, cw, ch};
    SDL_SetRenderClipRect(renderer_, &clip);

    // Horizontal scrollbar geometry (pixel-based ratio over contentW_).
    const int maxScrollX = std::max(0, contentW_ - cw);
    scrollX_ = std::clamp(scrollX_, 0, maxScrollX);
    hTrackY = listBottom + 2;
    hTrackW = cw;
    const float hRatio = contentW_ <= 0 ? 1.0f
        : static_cast<float>(cw) / static_cast<float>(contentW_);
    hThumbW = std::max(20, static_cast<int>(hTrackW * hRatio));
    const int hRange = hTrackW - hThumbW;
    const float hScrollRatio = maxScrollX > 0
        ? static_cast<float>(scrollX_) / static_cast<float>(maxScrollX)
        : 0.0f;
    hThumbX = kMargin + (hRange > 0
        ? static_cast<int>(hScrollRatio * static_cast<float>(hRange))
        : 0);

    // Compute scrollbar geometry (row-based ratio, not pixels).
    scrollbarTrackX = winW_ - kMargin - 12;
    scrollbarTrackY = listTop;
    scrollbarTrackH = ch;
    const float ratio = rows.empty() ? 1.0f
        : static_cast<float>(visible) / static_cast<float>(rows.size());
    scrollbarThumbH = std::max(20, static_cast<int>(ch * ratio));
    const int trackRange = ch - scrollbarThumbH;
    const float scrollRatio = maxScroll > 0
        ? static_cast<float>(scroll_) / static_cast<float>(maxScroll)
        : 0.0f;
    scrollbarThumbY = scrollbarTrackY + (trackRange > 0
        ? static_cast<int>(scrollRatio * static_cast<float>(trackRange))
        : 0);

    for (int i = 0; i < visible; ++i) {
        const int idx = scroll_ + i;
        if (idx >= static_cast<int>(rows.size())) break;
        const FileResult& p = *rows[idx];
        const int y = listTop + i * kRowH;
        const bool selected = IsRowSelected(p);
        if (selected) {
            FillRect(renderer_, kMargin, y, cw, kRowH, kRowSel);
        } else if (i % 2 == 0) {
            FillRect(renderer_, kMargin, y, cw, kRowH, kPanel);
        }

        // Fixed checkbox gutter; the text below scrolls horizontally and is
        // clipped to the right of the checkbox so it can never paint over it.
        const int cbx = kRowCheckX;
        const int cby = y + (kRowH - kRowCheckSize) / 2;
        // Rows with an empty relativePath (root-level error rows) are never
        // selectable: draw a faded, disabled-looking checkbox instead of the
        // active dark well + bright edge, so it reads as unusable without
        // shouting. M6: same disabled look for every row while a scan runs
        // (selection is locked then, but existing checks stay visible).
        if (p.relativePath.empty() || !selectionEnabled) {
            FillRect(renderer_, cbx, cby, kRowCheckSize, kRowCheckSize, kCheckDisFill);
            DrawRect(renderer_, cbx, cby, kRowCheckSize, kRowCheckSize, kCheckDisBorder);
        } else {
            FillRect(renderer_, cbx, cby, kRowCheckSize, kRowCheckSize, kField);
            DrawRect(renderer_, cbx, cby, kRowCheckSize, kRowCheckSize,
                     selected ? kAccent : kBorder);
        }
        if (selected) {
            // M6: a locked check keeps its mark, dimmed like the rest of the
            // disabled control.
            const RGBA mark = selectionEnabled ? kTextHi : kTextLo;
            SDL_SetRenderDrawColor(renderer_, mark.r, mark.g, mark.b, mark.a);
            SDL_RenderLine(renderer_, static_cast<float>(cbx + 3),
                           static_cast<float>(cby + 3),
                           static_cast<float>(cbx + kRowCheckSize - 3),
                           static_cast<float>(cby + kRowCheckSize - 3));
            SDL_RenderLine(renderer_, static_cast<float>(cbx + 3),
                           static_cast<float>(cby + kRowCheckSize - 3),
                           static_cast<float>(cbx + kRowCheckSize - 3),
                           static_cast<float>(cby + 3));
        }

        const SDL_Rect textClip{kMargin + kRowCheckHitW, y, cw - kRowCheckHitW, kRowH};
        SDL_SetRenderClipRect(renderer_, &textClip);
        DrawTextVCenter(renderer_, fontBody_, ToUtf8(StatusName(p.status)),
                        kRowStatusX - scrollX_, y, kRowH, StatusColor(p.status));
        // Full untruncated text: overflow is reachable via the horizontal
        // scrollbar below (the list clip cuts it visually).
        std::wstring head, tail;
        RowHeadTail(p, head, tail);
        // Bold only the file name (last component with extension), not the path.
        const size_t sep = head.find_last_of(L"\\/");
        const std::string dirU8 =
            ToUtf8(sep == std::wstring::npos ? std::wstring() : head.substr(0, sep + 1));
        const std::string nameU8 =
            ToUtf8(sep == std::wstring::npos ? head : head.substr(sep + 1));
        int tx = kRowTextX - scrollX_;
        tx += DrawTextVCenterW(renderer_, fontBody_, dirU8, tx, y, kRowH, kTextHi);
        if (!nameU8.empty()) {
            tx += DrawTextVCenterBold(renderer_, fontBody_, nameU8, tx, y, kRowH, kTextHi);
        }
        if (!tail.empty()) {
            DrawTextVCenter(renderer_, fontBody_, ToUtf8(tail), tx, y, kRowH, kTextHi);
        }
        SDL_SetRenderClipRect(renderer_, &clip);
    }

    SDL_SetRenderClipRect(renderer_, nullptr);

    // Scrollbar track and thumb (drawn outside the list clip so it is visible).
    FillRect(renderer_, scrollbarTrackX, scrollbarTrackY, 12, ch, kPanel);
    DrawRect(renderer_, scrollbarTrackX, scrollbarTrackY, 12, ch, kBorder);
    if (rows.size() > static_cast<size_t>(visible)) {
        FillRect(renderer_, scrollbarTrackX + 1, scrollbarThumbY, 10, scrollbarThumbH, kAccent);
    } else {
        FillRect(renderer_, scrollbarTrackX + 1, scrollbarTrackY + 1, 10, ch - 2, kBorder);
    }

    // Horizontal scrollbar strip below the list (same model, transposed).
    FillRect(renderer_, kMargin, hTrackY, hTrackW, 12, kPanel);
    DrawRect(renderer_, kMargin, hTrackY, hTrackW, 12, kBorder);
    if (contentW_ > cw) {
        FillRect(renderer_, hThumbX + 1, hTrackY + 1, hThumbW - 2, 10, kAccent);
    } else {
        FillRect(renderer_, kMargin + 1, hTrackY + 1, hTrackW - 2, 10, kBorder);
    }
}

void AppUI::DrawSummary(int summaryY, uint64_t hashingErrors) {
    const Stats& st = uiResults_.stats;
    std::string s =
        "File: src " + Group(st.sourceFiles) + " / dst " + Group(st.destFiles) +
        "   Identici " + Group(st.identicalFiles) +
        "   Mancanti " + Group(st.missingFiles) +
        "   Extra " + Group(st.extraFiles) +
        "   Dim.diversa " + Group(st.sizeMismatch) +
        "   Errori " + Group(st.readErrors + st.accessDenied + st.changedDuringScan);
    if (hashingErrors > 0) {
        s += "   Err.hash " + Group(hashingErrors);
    }
    if (st.identicalPartialFiles > 0) {
        s += "   Ident.parz. " + Group(st.identicalPartialFiles);
    }
    if (st.contentMismatchPartial > 0) {
        s += "   Cont.parz. " + Group(st.contentMismatchPartial);
    }
    DrawText(renderer_, fontBody_, s, kMargin, summaryY, kTextLo);
}

} // namespace bv::ui
