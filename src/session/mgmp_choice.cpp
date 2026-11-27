// mgmp_choice -- see mgmp_choice.h for why replicating the CHOICE replaces
// replicating everything the choice does.
#include "mgmp_peerlog.h"
#include "mgmp_startrun.h"
#include "mgmp_house.h"
#include "mgmp_house_shop.h"
#include "mgmp_choice.h"
#include "mgmp_catsync.h"
#include "mgmp_follow.h"
#include "mgmp_classpick.h"
#include "mgmp_cutscene.h"
#include "mgmp_invsync.h"
#include "mgmp_lockstep.h"
#include "mgmp_net.h"
#include "mgmp_config.h"
#include "mgmp_tuning.h"
#include "mgmp_mem.h"
#include "mgmp_log.h"
#include "mgmp_addresses.h"
#include "mgmp_resolve.h"
#include "mgmp_rng.h"
#include "MinHook.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <vector>

namespace mgmp {
namespace {

// --- the two option arrays -------------------------------------------------
//
// Both are {T* begin, T* end} with sizeof(T) == 240, and both are built in
// authored file order. Read off setupActionChoice__inner_0 (v20 = *(v1+28),
// v161 = *(v1+29), then "v20 += 240") and off the level-up button callback,
// which resolves *(LevelUpScreen+864) + 240 * index.
constexpr uintptr_t kEvt_OptBegin  = 224;
constexpr uintptr_t kEvt_OptEnd    = 232;
constexpr uintptr_t kEvt_Cat       = 296;   // the event's subject CatData

constexpr uintptr_t kLvl_OptBegin  = 864;
constexpr uintptr_t kLvl_OptEnd    = 872;
constexpr uintptr_t kLvl_Committed = 792;   // select_option's "already chose" guard
constexpr uintptr_t kLvl_Cat       = 0xA0;  // the CatData being levelled

constexpr uintptr_t kOptStride     = 240;

// An event option entry's stat key -- "str".."lck", "coins", "quest", "none",
// "home". A std::string at entry+64, compared against exactly those literals
// all the way through setupActionChoice.
constexpr uintptr_t kEvtOpt_Stat = 64;
// A LevelUpOption's type (1 stats, 2/3 pools, 4/7 ability, 5, 6 item) and its
// authored name, both read straight off select_option's own switch.
constexpr uintptr_t kLvlOpt_Type = 0;
constexpr uintptr_t kLvlOpt_Name = 200;

// The shipped UI pads out to 4 buttons per screen. This bound only has to be
// loose enough not to reject a legitimate list and tight enough to refuse a
// wild pointer.
constexpr uint32_t kMaxOptions = 64;

using fn_cap = void (__fastcall*)(void*);
using fn_button_press = void (__fastcall*)(void*, uint8_t);
using fn_button_allows = bool (__fastcall*)(void*, int32_t, uint8_t);
using fn_button_find = void* (__fastcall*)(void*, void*, uint8_t);

struct EventNextButton {
    void* screen = nullptr;
    void* button = nullptr;
    uint64_t cookie = 0;
    uint64_t node_seed = 0;
    uint64_t cat = 0;
    uint32_t rewards_left = 0;
    char event[48] = {};
    bool pressed = false;
};

struct EventNextPick { ChoiceMsg msg; uint8_t from; };

// A level-up bought in a shop opens from inside the purchase, which only the host
// makes. The tail of that branch (sub_14079ACB0, type 12) is all the client needs:
// it hands sub_14079C5C0 the scene on top, the Shop and a list of cats, and the
// transition takes the list over. Its callback reads Shop+0x20 and +0x28 when the
// fade ends, so a null Shop crashes a second later: measured 2026-11-03. The options
// then roll from the cat alone, so the two screens match. The cat comes from the
// host because the pick in front of this call, sub_14079B2C0, is not worth repeating.
constexpr uintptr_t kRva_SceneMgr   = 0x13C5BA8;  // data
constexpr uintptr_t kRva_LevelOpen  = 0x79C5C0;
constexpr uintptr_t kRva_SceneTop   = 0x96B3E0;
constexpr uintptr_t kRva_CatVecCopy = 0x483A0;
constexpr uintptr_t kMgr_Busy       = 0x38;
constexpr uintptr_t kMgr_Scenes     = 0x18;
constexpr uintptr_t kScene_Leaving  = 0x4B0;

// This peer's Shop. Nothing the mod holds reaches it and it is not in its scene's
// component list (measured 2026-11-03: the walk found none), so it is taken from
// the one call Shop overrides past the base's bookkeeping, slot 10 of its table.
// Whether that runs once or every frame does not matter here: only a live Shop
// runs it, and choice_on_node_entered forgets it, so a dead shop is never used.
constexpr uintptr_t kRva_ShopVtable = 0xF03A88;
constexpr uintptr_t kRva_ShopStart  = 0x797EA0;
constexpr uint32_t  kShopStartSlot  = 10;

struct CatVec { uint32_t cap, count; void** data; };   // CustomVector<CatData*>
struct LevelArgs { void* shop; CatVec cats; };

using fn_vec_copy   = void  (__fastcall*)(CatVec*, const CatVec*);
using fn_scene_top  = void* (__fastcall*)(void*);
using fn_level_open = void* (__fastcall*)(void*, void*, void*, LevelArgs*);
using fn_shop_start = void* (__fastcall*)(void*, void*, void*, void*);

fn_shop_start o_shop_start = nullptr;
void*         g_shop       = nullptr;

void* __fastcall shop_start(void* self, void* b, void* c, void* d) {
    g_shop = self;
    house_shop_update(self);
    return o_shop_start(self, b, c, d);
}

void watch_shop(uintptr_t base) {
    if (o_shop_start) return;
    void** slot = (void**)(base + kRva_ShopVtable) + kShopStartSlot;
    void*  have = nullptr;
    DWORD  prot = 0;
    if (!mem_read(slot, &have, sizeof(have)) || (uintptr_t)have != base + kRva_ShopStart ||
        !VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &prot)) {
        log_line("CHOICE", "!! the Shop table moved -- a shop level-up opens on the host"
                           " only");
        return;
    }
    o_shop_start = (fn_shop_start)have;
    *slot = (void*)&shop_start;
    VirtualProtect(slot, sizeof(void*), prot, &prot);
}

struct State {
    bool on        = false;
    bool is_client = false;

    // Resolved from the module base, prologue-checked, exactly like catsync's
    // call targets: a bad address here would run an unrelated function with our
    // arguments on the game's stack.
    uintptr_t base     = 0;
    bool      resolved = false;
    fn_cap    evt_commit = nullptr;   // sub_140937F30
    fn_cap    lvl_click  = nullptr;   // sub_140386810

    void* world_event  = nullptr;   // latest WorldEvent*,    from its update
    void* level_screen = nullptr;   // latest LevelUpScreen*, from its update
    uint64_t event_cat = 0;
    EventNextButton event_next;
    std::vector<EventNextPick> event_next_picks;
    fn_cap o_event_result_buttons = nullptr;
    fn_button_press o_event_button_press = nullptr;
    fn_button_allows event_button_allows = nullptr;
    fn_button_find event_button_find = nullptr;
    bool event_next_hooked = false;

    // A CHOICE can arrive before this peer's screen exists -- the client is
    // following the host into the node and may not have opened it yet. Hold it
    // rather than dropping it, the way mgmp_follow holds a node.
    bool     pending[2]          = {false, false};
    // The node the host was standing in when it made the choice, and the node
    // this peer is standing in now. A held choice may only be applied when the
    // two agree -- the single check that stops a choice outliving its node.
    uint64_t pending_seed[2]     = {0, 0};
    uint64_t here_seed           = 0;

    // NODES THIS PEER WILL NEVER ENTER, so a choice that arrives for one after
    // the fact can be refused instead of held forever.
    //
    // The order is not fixed: mgmp_follow can discard a node before the host
    // has even made its choice there, in which case the CHOICE arrives second
    // and there is nothing held for choice_on_node_skipped to drop. Without
    // this ring that message would sit in the pending slot indefinitely and
    // block the next real one.
    //
    // Same device, and the same 16 entries, as the retired-battle_id ring in
    // mgmp_battleid.h -- and for the same reason: an id that falls off the end
    // degrades to "unknown, hold it", never to a wrong apply.
    static constexpr uint32_t kSkippedRing = 16;
    uint64_t skipped[kSkippedRing] = {};
    uint32_t skipped_next          = 0;
    uint32_t pending_index[2]    = {0, 0};
    uint32_t pending_count[2]    = {0, 0};
    uint32_t pending_aux[2]      = {0, 0};
    char     pending_name[2][48] = {};
    bool     pending_warned[2]   = {false, false};
    uint64_t pending_cat         = 0;   // the cat a held level-up choice is for

    // HOST: what the client picked for its own cats. A queue, because the client
    // can finish two screens while the host is still on an earlier one.
    struct PeerPick {
        uint8_t  kind = 0;
        uint64_t cat = 0;
        uint32_t index = 0, count = 0;
        uint32_t aux = 0;
        char     name[48] = {};
    };
    static constexpr uint32_t kMaxPicks = 8;
    PeerPick picks[kMaxPicks];
    uint32_t pick_count = 0;
    uint64_t released_cat = 0;    // a pick that could not apply; the host decides
    // CLIENT: the cat whose level-up the host's pick was just put on, and when.
    // A passive that replaces one opens the replace panel here too, and that
    // panel's choice is not the host's to send: on 2026-11-07 the friend's
    // screen came back to its options after the host's EternalHealth and sat
    // there, its clicks suppressed. So it comes back to this player.
    uint64_t lvl_applied_cat = 0;
    uint64_t lvl_applied_at  = 0;
    void*    said_screen  = nullptr;
    void*    said_event   = nullptr;

    // Not every level-up reaches the client: one bought in a shop opens on the
    // host alone, since the client buys nothing. So the host only waits for a
    // client that said it has the screen, and gives it kOpenWaitMs to say so.
    static constexpr uint64_t kOpenWaitMs = 5000;
    uint64_t client_open_cat = 0;
    uint64_t screen_at       = 0;

    // A shop level-up: the host notes the purchase, and the client holds the
    // cat until it stands in the same shop.
    fn_vec_copy   vec_copy   = nullptr;
    fn_scene_top  scene_top  = nullptr;
    fn_level_open level_open = nullptr;
    bool     shop_bought = false;
    // The stream the host's shop level-up rolled from, for the client's to roll
    // from too (see lvl_init).
    uint64_t shop_rng[4] = {};
    uint8_t  shop_rng_have = 0;   // client: halves arrived, bit per half
    // This player's level-up pick, held until its screen closes: a passive
    // opens the replace panel on the same screen with +792 already set, and a
    // cancel there clears +792 again -- sent at the click or at +792, a
    // cancelled passive stuck the other screen open (2026-11-06, twice).
    ChoiceMsg lvl_pick{};
    void*     lvl_pick_screen = nullptr;
    bool      lvl_pick_have = false;
    uint64_t  lvl_pick_seen = 0;    // the last update of that screen, taken
    uint64_t shop_open_uid = 0;   // client: the cat whose shop level-up it is opening
    uint8_t* pre_data = nullptr;  // client: that cat as the host had it before
    uint32_t pre_size = 0;
    uint64_t pre_id   = 0;
    uint64_t pre_hash = 0;
    void*    o_lvl_init = nullptr;
    void*    o_reroll   = nullptr;
    // A passive's replace panel: the owner's choice of slot rides on its pick
    // (aux >> 16, slot + 1), and the other screen takes that slot without the
    // panel (2026-11-10: the panel opened on both, each could pick its own).
    void*    o_repl_panel = nullptr;
    void*    o_repl_call  = nullptr;
    int32_t  repl_want    = -1;      // set across inject_level
    bool     repl_due     = false;   // the panel was asked for and not built

    // The other player's rerolls of a level-up screen, played here in order
    // once that cat's screen is up, each from the stream the owner rolled from.
    struct Reroll {
        uint64_t cat = 0;
        uint64_t s[4] = {};
        uint32_t seq = 0;
        uint8_t  have = 0;   // halves arrived, bit per half
        uint64_t at = 0;
    };
    static constexpr uint32_t kMaxRerolls = 8;
    Reroll   rerolls[kMaxRerolls];
    uint32_t reroll_count = 0;
    uint32_t reroll_seq   = 0;
    uint64_t level_seen_at = 0;   // the last level-up screen update
    bool     level_mine    = false;   // ...and its cat is this player's
    uint64_t shop_cat    = 0;
    uint64_t shop_seed   = 0;
    uint64_t shop_at     = 0;

    // A screen opened under the client's inventory is hidden by it, and the
    // player does not know to look. Wait for the inventory to close, for this
    // long: past it the screen is there to find when the inventory does close.
    static constexpr uint64_t kShopHoldMs = 15000;

    // Set while we drive the game's own commit path, so the hook that exists to
    // SWALLOW a click does not swallow the click we just injected. Not
    // thread-local: every path that touches it is the game thread.
    bool injecting = false;

    uint32_t sent      = 0;
    uint32_t applied   = 0;
    uint32_t swallowed = 0;

    CRITICAL_SECTION cs;
    bool cs_ready = false;
};

State g;

struct Guard {
    Guard()  { if (g.cs_ready) EnterCriticalSection(&g.cs); }
    ~Guard() { if (g.cs_ready) LeaveCriticalSection(&g.cs); }
};

const char* kind_name(uint8_t k) { return k == kChoiceLevelUp ? "level-up" : "event"; }

// Both called with the Guard held.
void remember_skipped(uint64_t seed) {
    if (!seed) return;
    for (uint32_t i = 0; i < State::kSkippedRing; ++i)
        if (g.skipped[i] == seed) return;          // already known, keep it once
    g.skipped[g.skipped_next] = seed;
    g.skipped_next = (g.skipped_next + 1) % State::kSkippedRing;
}

bool was_skipped(uint64_t seed) {
    if (!seed) return false;
    for (uint32_t i = 0; i < State::kSkippedRing; ++i)
        if (g.skipped[i] == seed) return true;
    return false;
}

// --- reading a std::string out of the game ---------------------------------
//
// MSVC's std::string is {union{char buf[16]; char* ptr;}, size, capacity}, so
// the characters are inline when capacity <= 15 and behind a pointer otherwise.
// Copy at most cap-1 and always terminate: a garbled length must not walk.
bool read_game_string(const void* str, char* out, uint32_t cap) {
    if (!out || cap == 0) return false;
    out[0] = '\0';
    if (!str) return false;
    uint64_t len = 0, capacity = 0;
    if (!mem_read((const uint8_t*)str + 16, &len, sizeof(len))) return false;
    if (!mem_read((const uint8_t*)str + 24, &capacity, sizeof(capacity))) return false;
    if (len > 4096) return false;                  // not a string we recognise
    const uint8_t* chars = (const uint8_t*)str;
    if (capacity > 15) {
        void* p = nullptr;
        if (!mem_read((const uint8_t*)str, &p, sizeof(p)) || !p) return false;
        chars = (const uint8_t*)p;
    }
    uint32_t n = (uint32_t)len;
    if (n > cap - 1) n = cap - 1;
    if (n && !mem_read(chars, out, n)) { out[0] = '\0'; return false; }
    out[n] = '\0';
    return true;
}

// --- the option arrays -----------------------------------------------------

bool read_options(const void* screen, uintptr_t begin_off, uintptr_t end_off,
                  uint8_t*& begin, uint32_t& count) {
    begin = nullptr; count = 0;
    if (!screen) return false;
    uint8_t* b = nullptr; uint8_t* e = nullptr;
    if (!mem_read((const uint8_t*)screen + begin_off, &b, sizeof(b))) return false;
    if (!mem_read((const uint8_t*)screen + end_off,   &e, sizeof(e))) return false;
    if (!b || e < b) return false;
    const uintptr_t bytes = (uintptr_t)(e - b);
    if (bytes % kOptStride) return false;           // not the array we think it is
    const uintptr_t n = bytes / kOptStride;
    if (n == 0 || n > kMaxOptions) return false;
    begin = b; count = (uint32_t)n;
    return true;
}

void option_name(uint8_t kind, const uint8_t* entry, char* out, uint32_t cap) {
    const uintptr_t off = (kind == kChoiceLevelUp) ? kLvlOpt_Name : kEvtOpt_Stat;
    if (!read_game_string(entry + off, out, cap)) snprintf(out, cap, "?");
}

uint32_t option_type(const uint8_t* entry) {
    uint32_t t = 0;
    mem_read(entry + kLvlOpt_Type, &t, sizeof(t));
    return t;
}

// --- injecting -------------------------------------------------------------
//
// Both are the game's own commit path with our index substituted, rather than a
// reimplementation of what the commit does. That matters: sub_140937F30 also
// sets MewDirector+1812 and calls sub_14091AA00, and the level-up callback also
// copy-constructs the LevelUpOption through sub_14037BBB0. Neither is something
// worth reproducing by hand.

bool inject_event(uint32_t index) {
    uint8_t* begin = nullptr; uint32_t count = 0;
    if (!read_options(g.world_event, kEvt_OptBegin, kEvt_OptEnd, begin, count)) return false;
    if (index >= count) return false;

    // sub_140937F30 reads only a1+8 and a1+16 and never touches the vftable
    // slot, so a bare three-qword block is a complete capture for it.
    void* cap[3] = { nullptr, g.world_event, begin + (uintptr_t)index * kOptStride };
    if (!g.evt_commit) return false;
    // Calling the spliced address re-enters our own hook, which sees `injecting`
    // and answers "run the original" -- so the game's commit runs exactly once
    // and we do not need the trampoline exposed outside mgmp_hooks.cpp.
    g.injecting = true;
    g.evt_commit(cap);
    g.injecting = false;
    return true;
}

// THE PASSIVE REPLACE PANEL. select_option, for a passive the cat has no room
// for, builds it through sub_140386900 and hands it a std::function whose
// _Do_call is sub_140387D10: capture {vftable, LevelUpScreen*, LevelUpOption},
// argument int* -- -1 is a cancel (+792 cleared), anything else puts the
// passive in slot (n - 100) and finishes the screen (sub_140383E90).
constexpr uintptr_t kRva_ReplPanel = 0x386900;
constexpr uintptr_t kRva_ReplCall  = 0x387D10;
constexpr uintptr_t kRva_ReplVtbl  = 0xF13B38;
const uint8_t kReplPanelPrologue[10] = { 0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18 };
const uint8_t kReplCallPrologue[10]  = { 0x48, 0x89, 0x6C, 0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20 };
using fn_repl_call  = void  (__fastcall*)(void*, int32_t*);
using fn_repl_panel = void* (__fastcall*)(void*, void*, void*, void*, void*, void*, void*, void*);

bool safe_repl_call(void* impl, int32_t* slot) {
    __try { ((fn_repl_call)g.o_repl_call)(impl, slot); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// `aux` is the pick's: a replace slot in its top half, if the owner had one.
bool inject_level(uint32_t index, uint32_t aux = 0) {
    uint8_t* begin = nullptr; uint32_t count = 0;
    if (!read_options(g.level_screen, kLvl_OptBegin, kLvl_OptEnd, begin, count)) return false;
    if (index >= count) return false;

    // sub_140386810's capture is {vftable, LevelUpScreen*, int index}; it reads
    // the index as a 32-bit signed at +16 and does the +240*index itself.
    struct Cap { void* vt; void* screen; int32_t index; int32_t pad; };
    Cap cap = { nullptr, g.level_screen, (int32_t)index, 0 };
    if (!g.lvl_click) return false;
    const uint32_t r = aux >> 16;
    // No slot from the owner: on the owner the passive had room. Here it may
    // not -- the owner's cat can arrive first with the passive already in it --
    // and the panel then sat on this screen with nothing to answer it. It takes
    // the first slot instead; the owner's cat, pushed after, puts it right.
    const int32_t kReplFallback = 100;
    const bool fallback = !r;
    const int32_t want = r ? (int32_t)r - 1 : kReplFallback;
    g.repl_want = g.o_repl_call ? want : -1;
    g.repl_due  = false;
    g.injecting = true;
    g.lvl_click(&cap);
    g.injecting = false;
    g.repl_want = -1;
    if (g.repl_due) {
        // The panel was not built: its callback runs here with the owner's
        // slot, from a capture made of this screen's own option.
        g.repl_due = false;
        alignas(16) uint8_t impl[16 + kOptStride] = {};
        *(uintptr_t*)impl = g.base + kRva_ReplVtbl;
        *(void**)(impl + 8) = g.level_screen;
        memcpy(impl + 16, begin + (uintptr_t)index * kOptStride, kOptStride);
        int32_t slot = want;
        g.injecting = true;
        const bool ok = safe_repl_call(impl, &slot);
        g.injecting = false;
        if (!ok)
            log_line("CHOICE", "!! the passive's replace into slot %d failed", slot - 100);
        else if (fallback)
            log_line("CHOICE", "the passive had no room here and did on the owner's screen -- it"
                               " took slot 0 here, no replace panel; the owner's cat follows");
        else
            log_line("CHOICE", "the passive took slot %d, as on the owner's screen -- no replace"
                               " panel here", slot - 100);
    }
    return true;
}

uint64_t screen_cat(const void* screen, uintptr_t off) {
    void*    cat = nullptr;
    uint64_t id  = 0;
    if (!mem_read((const uint8_t*)screen + off, &cat, sizeof(cat)) || !cat) return 0;
    mem_read(cat, &id, sizeof(id));
    return id;
}

// HOST: the screen is for a client's cat, so its owner's pick is what commits it.
// A pick that cannot apply hands the screen to the host: waiting for a click that
// has already happened would leave it stuck.
void apply_peer_pick(uint8_t kind, void* screen, uint64_t cat) {
    uint32_t at = g.pick_count;
    for (uint32_t i = g.pick_count; i-- > 0;)
        if (g.picks[i].kind == kind && g.picks[i].cat == cat) at = i;
    if (at == g.pick_count) return;

    const uintptr_t bo = (kind == kChoiceLevelUp) ? kLvl_OptBegin : kEvt_OptBegin;
    const uintptr_t eo = (kind == kChoiceLevelUp) ? kLvl_OptEnd   : kEvt_OptEnd;
    uint8_t* begin = nullptr; uint32_t count = 0;
    if (!read_options(screen, bo, eo, begin, count)) return;

    const State::PeerPick p = g.picks[at];
    for (uint32_t i = at + 1; i < g.pick_count; ++i) g.picks[i - 1] = g.picks[i];
    --g.pick_count;

    if (p.index >= count || p.count != count) {
        log_line("CHOICE", "!! the client chose %s option %u/%u and this screen has %u --"
                           " the host decides this one", kind_name(kind), p.index, p.count,
                 count);
        g.released_cat = cat;
        return;
    }
    char mine[48] = {};
    uint32_t pick = p.index;
    option_name(kind, begin + (uintptr_t)pick * kOptStride, mine, sizeof(mine));
    if (strcmp(mine, p.name) != 0) {
        // The two screens rolled their options apart (2026-11-05: a level-up with
        // the dice item, the friend's "Two" second there and third here). The
        // client meant the option, not the place: the same one here, if there is.
        uint32_t same = count;
        char all[192] = {};
        size_t at_all = 0;
        for (uint32_t i = 0; i < count; ++i) {
            char nm[48] = {};
            option_name(kind, begin + (uintptr_t)i * kOptStride, nm, sizeof(nm));
            at_all += _snprintf_s(all + at_all, sizeof(all) - at_all, _TRUNCATE, "%s%s",
                                  i ? ", " : "", nm);
            if (same == count && strcmp(nm, p.name) == 0) same = i;
        }
        if (same < count) {
            log_line("CHOICE", "%s option %u is '%s' here but '%s' on the client -- taking"
                               " '%s', which is option %u here", kind_name(kind), p.index, mine,
                     p.name, p.name, same);
            pick = same;
            option_name(kind, begin + (uintptr_t)pick * kOptStride, mine, sizeof(mine));
        } else {
            log_line("CHOICE", "!! %s option %u is '%s' here but '%s' on the client, and '%s'"
                               " is not offered here (%s) -- taking option %u anyway",
                     kind_name(kind), p.index, mine, p.name, p.name, all, p.index);
        }
    }
    const bool ok = (kind == kChoiceLevelUp) ? inject_level(pick, p.aux) : inject_event(pick);
    if (ok) {
        ++g.applied;
        log_line("CHOICE", "applied the client's %s choice: option %u/%u ('%s')",
                 kind_name(kind), pick, count, mine);
    } else {
        log_line("CHOICE", "!! failed to apply the client's %s choice %u", kind_name(kind),
                 p.index);
        g.released_cat = cat;
    }
}

bool safe_open_level(void* scene, void* cat, void* shop) {
    __try {
        void*  one = cat;
        CatVec src{ 1, 1, &one };
        LevelArgs args{};
        args.shop = shop;
        g.vec_copy(&args.cats, &src);       // the game's heap: the game frees it
        return g.level_open(scene, g.scene_top(scene), nullptr, &args) != nullptr;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool prologue_is(uintptr_t addr, const char* bytes, size_t n) {
    char have[8] = {};
    return mem_read((const void*)addr, have, n) && memcmp(have, bytes, n) == 0;
}

void* transition_scene() {
    void* mgr = nullptr;
    if (!mem_read((const void*)(g.base + kRva_SceneMgr), &mgr, sizeof(mgr)) || !mgr) return nullptr;
    uint8_t busy = 0;
    if (!mem_read((const uint8_t*)mgr + kMgr_Busy, &busy, 1) || busy) return nullptr;
    void* list = nullptr;
    void* scene = nullptr;
    if (!mem_read((const uint8_t*)mgr + kMgr_Scenes, &list, sizeof(list)) || !list ||
        !mem_read((const uint8_t*)list + 8, &scene, sizeof(scene)) || !scene ||
        !mem_read((const uint8_t*)scene + kScene_Leaving, &busy, 1) || busy) return nullptr;
    return scene;
}

// The result screen's builder gives the arrow either the `ok` or `skip`
// movie key. Both use Event_ExitButton; a reward's separate accept button
// does not. Each skipped reward removes one 0x60-byte entry and rebuilds it.
constexpr uintptr_t kRva_EventResultButtons = 0x91E550;
constexpr uintptr_t kRva_ButtonFind = 0x97C4F0;
constexpr uintptr_t kRva_ButtonPress = 0x97E8E0;
constexpr uintptr_t kRva_ButtonAllows = 0x97EAF0;
constexpr uintptr_t kRva_ButtonVtbl = 0xEE2048;
constexpr uintptr_t kEvt_RewardBegin = 0x1A58;
constexpr uintptr_t kEvt_RewardEnd = 0x1A60;
constexpr uintptr_t kEvt_RewardChoice = 0x1A70;
constexpr uintptr_t kEvt_RewardStride = 0x60;
constexpr uint32_t kMaxEventRewards = 64;

bool event_next_online() {
    return g.on && g.event_next_hooked && net_active() && net_peer_count() >= 2;
}

void* find_result_button(void* movie, const char* key) {
    // The game's lookup consumes its string argument. Use inline storage and
    // pass create=0 so only an existing button can be returned.
    struct InlineString { char text[16]; uint64_t length, capacity; };
    InlineString name{{}, strlen(key), 15};
    memcpy(name.text, key, name.length);
    __try { return g.event_button_find(movie, &name, 0); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

bool is_result_arrow(void* button) {
    if (!button) return false;
    uintptr_t vtable = 0;
    char style[32] = {};
    return mem_read(button, &vtable, sizeof(vtable)) && vtable == g.base + kRva_ButtonVtbl &&
           read_game_string((uint8_t*)button + 0x1F8, style, sizeof(style)) &&
           strcmp(style, "Event_ExitButton") == 0;
}

void __fastcall event_result_buttons(void* screen) {
    g.o_event_result_buttons(screen);
    if (!event_next_online()) return;
    Guard guard;
    const EventNextButton previous = g.event_next;
    g.event_next = {};

    const auto* evt = (const uint8_t*)screen;
    void* movie = nullptr;
    uintptr_t begin = 0, end = 0;
    uint8_t reward_choice = 0;
    EventNextButton next{};
    next.screen = screen;
    next.node_seed = follow_here_seed();
    if (!next.node_seed ||
        !read_game_string(evt + kEvt_EventName, next.event, sizeof(next.event)) || !next.event[0] ||
        !mem_read(evt + 0x40, &movie, sizeof(movie)) || !movie ||
        !mem_read(evt + kEvt_RewardBegin, &begin, sizeof(begin)) ||
        !mem_read(evt + kEvt_RewardEnd, &end, sizeof(end)) || end < begin ||
        !mem_read(evt + kEvt_RewardChoice, &reward_choice, 1) ||
        (end - begin) % kEvt_RewardStride || (end - begin) / kEvt_RewardStride > kMaxEventRewards) return;
    next.rewards_left = (uint32_t)((end - begin) / kEvt_RewardStride);
    next.cat = screen_cat(screen, kEvt_Cat);
    if (!next.cat && screen == g.said_event) next.cat = g.event_cat;
    next.button = find_result_button(movie, reward_choice && next.rewards_left ? "ok" : "skip");
    if (!is_result_arrow(next.button) ||
        !mem_read((const uint8_t*)next.button - 8, &next.cookie, sizeof(next.cookie))) return;
    next.pressed = previous.pressed && previous.screen == screen &&
                   previous.node_seed == next.node_seed && previous.rewards_left == next.rewards_left;
    g.event_next = next;
}

bool event_next_button_live(const EventNextButton& next) {
    uint64_t cookie = 0;
    return next.button &&
           mem_read((const uint8_t*)next.button - 8, &cookie, sizeof(cookie)) && cookie == next.cookie &&
           is_result_arrow(next.button);
}

bool event_next_button_ready(void* button, uint8_t force) {
    const auto* b = (const uint8_t*)button;
    uint8_t locked = 0;
    uint32_t status = 0;
    double cooldown[2] = {};
    void* callback = nullptr;
    if (!transition_scene() ||
        !mem_read(b + 0x59, &locked, 1) || (locked && !force) ||
        !mem_read(b + 0x2FC, &status, sizeof(status)) || status == 1 ||
        !mem_read(b + 0x60, cooldown, sizeof(cooldown)) ||
        !std::isfinite(cooldown[0]) || !std::isfinite(cooldown[1]) || cooldown[0] > cooldown[1] ||
        !mem_read(b + 0xF0, &callback, sizeof(callback)) || !callback) return false;
    __try { return g.event_button_allows(button, -1, 0); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void __fastcall event_button_press(void* button, uint8_t force) {
    if (!event_next_online() || button != g.event_next.button) {
        g.o_event_button_press(button, force);
        return;
    }
    Guard guard;
    auto& next = g.event_next;
    if (!event_next_button_live(next) || next.node_seed != follow_here_seed()) {
        g.o_event_button_press(button, force);
        return;
    }
    if (next.pressed || !lockstep_cat_mine(next.cat)) return;
    if (!event_next_button_ready(button, force)) return;
    ChoiceMsg m{};
    m.kind = kChoiceEventNext;
    m.node_seed = next.node_seed;
    m.cat = next.cat;
    m.index = next.rewards_left;
    memcpy(m.name, next.event, sizeof(m.name));
    if (!net_send_choice(m)) {
        log_line("CHOICE", "!! could not send event next '%s'; the arrow is still available", m.name);
        return;
    }
    next.pressed = true;
    ++g.sent;
    log_line("CHOICE", "-> event next '%s' (%u rewards left)", m.name, m.index);
    g.o_event_button_press(button, force);
}

void apply_event_next(void* screen) {
    auto& next = g.event_next;
    if (!event_next_online() || next.screen != screen || next.node_seed != follow_here_seed() ||
        next.pressed || g.event_next_picks.empty() || !event_next_button_live(next)) return;
    const uint8_t owner = lockstep_cat_owner_peer(next.cat);
    if (owner == kNoPeer || owner == net_self()) return;
    const auto pick = std::find_if(g.event_next_picks.begin(), g.event_next_picks.end(),
        [&](const EventNextPick& p) {
            return p.from == owner && p.msg.node_seed == next.node_seed && p.msg.cat == next.cat &&
                   p.msg.index == next.rewards_left && strcmp(p.msg.name, next.event) == 0;
        });
    if (pick == g.event_next_picks.end() || !event_next_button_ready(next.button, 1)) return;
    const ChoiceMsg m = pick->msg;
    g.event_next_picks.erase(pick);
    next.pressed = true;
    ++g.applied;
    g.o_event_button_press(next.button, 1);
    log_line("CHOICE", "<- applied event next '%s' (%u rewards left) from peer %u",
             m.name, m.index, (unsigned)owner);
}

void clear_event_next_for_node(uint64_t seed) {
    auto& picks = g.event_next_picks;
    picks.erase(std::remove_if(picks.begin(), picks.end(), [seed](const EventNextPick& p) {
        return p.msg.node_seed == seed;
    }), picks.end());
}

bool install_event_next(uintptr_t base) {
    if (!prologue_is(base + kRva_EventResultButtons, "\x48\x89\x5C\x24\x08\x55\x56\x57", 8) ||
        !prologue_is(base + kRva_ButtonFind, "\x48\x89\x54\x24\x10\x53\x55\x56", 8) ||
        !prologue_is(base + kRva_ButtonPress, "\x48\x89\x74\x24\x18\x57\x48\x83", 8) ||
        !prologue_is(base + kRva_ButtonAllows, "\x48\x89\x5C\x24\x08\x48\x89\x6C", 8)) return false;
    void* build = (void*)(base + kRva_EventResultButtons);
    void* press = (void*)(base + kRva_ButtonPress);
    if (MH_CreateHook(build, (void*)&event_result_buttons, (void**)&g.o_event_result_buttons) != MH_OK)
        return false;
    if (MH_CreateHook(press, (void*)&event_button_press, (void**)&g.o_event_button_press) != MH_OK) {
        MH_RemoveHook(build);
        return false;
    }
    if (MH_EnableHook(build) != MH_OK || MH_EnableHook(press) != MH_OK) {
        MH_RemoveHook(build);
        MH_RemoveHook(press);
        return false;
    }
    g.event_button_find = (fn_button_find)(base + kRva_ButtonFind);
    g.event_button_allows = (fn_button_allows)(base + kRva_ButtonAllows);
    return true;
}

// Shared by both apply ticks.
void apply_pending(uint8_t kind, void* screen) {
    if (!g.pending[kind]) return;

    // NODE IDENTITY FIRST, BEFORE THE COUNT AND BEFORE THE NAME.
    //
    // The count and the name describe a screen; this describes WHICH NODE the
    // screen belongs to, and a choice about another node is not a choice about
    // this one however well its shape happens to match. Checking it last would
    // be checking it never: on 2026-08-25 a stale choice passed the count check
    // (both events offered 2 options) and the name check reported the
    // disagreement and obeyed it anyway.
    //
    // Both seeds must be known for this to mean anything. A zero on either side
    // is "not stated" -- a peer that has not entered a node this session, or a
    // pre-19 sender -- and unknown must not read as mismatched.
    //
    // A MISMATCH HOLDS, IT DOES NOT DROP, and the difference is the whole
    // correctness of the common case. The host publishes its choice the instant
    // it clicks, which is routinely BEFORE this peer has entered that node at
    // all -- the client is still finishing the previous one. At that moment the
    // seeds legitimately disagree and the choice is simply not due yet.
    // Dropping here would throw away every choice that arrives early, which is
    // most of them.
    //
    // Deciding a choice is stale needs the one fact this function does not
    // have: that the run has MOVED PAST the node it was made on. That is
    // choice_on_node_skipped's, and it is where the drop lives.
    if (g.pending_seed[kind] && g.here_seed &&
        g.pending_seed[kind] != g.here_seed) {
        if (!g.pending_warned[kind]) {
            g.pending_warned[kind] = true;
            log_line("CHOICE", "holding the host's %s choice %u -- it was made on node"
                               " %016llx and this peer is still in %016llx",
                     kind_name(kind), g.pending_index[kind],
                     (unsigned long long)g.pending_seed[kind],
                     (unsigned long long)g.here_seed);
        }
        return;
    }

    const uintptr_t bo = (kind == kChoiceLevelUp) ? kLvl_OptBegin : kEvt_OptBegin;
    const uintptr_t eo = (kind == kChoiceLevelUp) ? kLvl_OptEnd   : kEvt_OptEnd;

    uint8_t* begin = nullptr; uint32_t count = 0;
    if (!read_options(screen, bo, eo, begin, count)) {
        // The screen exists but its options are not built yet. Normal for a
        // frame or two; only worth a line if it never resolves.
        if (!g.pending_warned[kind]) {
            g.pending_warned[kind] = true;
            log_line("CHOICE", "holding the host's %s choice %u -- this peer's option"
                               " list is not built yet",
                     kind_name(kind), g.pending_index[kind]);
        }
        return;
    }

    const uint32_t want  = g.pending_index[kind];
    const uint32_t their = g.pending_count[kind];

    // Count first: if the two lists are different lengths the index means
    // nothing, and saying so beats picking the wrong option.
    // A level-up the host's pick cannot land on is this player's to finish:
    // the host has its pick, and with the clicks still suppressed the screen
    // could not be closed (2026-11-08: the host's d6 made eight options, the
    // friend's screen had four and sat there until a trip to the menu).
    auto release = [&]() {
        if (kind != kChoiceLevelUp || !g.is_client || !g.pending_cat) return;
        g.released_cat = g.pending_cat;
        log_line("CHOICE", "the level-up screen for cat %016llx is this player's to finish",
                 (unsigned long long)g.pending_cat);
    };
    if (their && their != count) {
        log_line("CHOICE", "!! host offered %u %s option(s), this peer built %u --"
                           " refusing to choose; the two screens are not the same screen",
                 their, kind_name(kind), count);
        g.pending[kind] = false;
        release();
        return;
    }
    if (want >= count) {
        log_line("CHOICE", "!! host chose %s option %u but this peer has only %u --"
                           " refusing", kind_name(kind), want, count);
        g.pending[kind] = false;
        release();
        return;
    }

    // Then the name. This is the cross-check that catches "same length,
    // different content", which is the failure an index cannot survive. It is
    // reported and then obeyed: the host DID press that button, and stalling
    // here would be worse than proceeding loudly.
    char mine[48] = {};
    option_name(kind, begin + (uintptr_t)want * kOptStride, mine, sizeof(mine));
    if (g.pending_name[kind][0] && strcmp(mine, g.pending_name[kind]) != 0)
        log_line("CHOICE", "!! %s option %u is '%s' here but '%s' on the host --"
                           " taking it anyway, the lists are the same length",
                 kind_name(kind), want, mine, g.pending_name[kind]);

    if (kind == kChoiceLevelUp) {
        const uint32_t mine_type = option_type(begin + (uintptr_t)want * kOptStride);
        if ((g.pending_aux[kind] & 0xFFFF) && mine_type != (g.pending_aux[kind] & 0xFFFF))
            log_line("CHOICE", "!! level-up option %u is type %u here but %u on the"
                               " host -- taking it anyway",
                     want, mine_type, g.pending_aux[kind] & 0xFFFF);
    }

    const bool ok = (kind == kChoiceLevelUp) ? inject_level(want, g.pending_aux[kind])
                                             : inject_event(want);
    g.pending[kind] = false;
    g.pending_warned[kind] = false;
    if (ok) {
        ++g.applied;
        if (kind == kChoiceLevelUp && g.is_client) {
            g.lvl_applied_cat = g.pending_cat;
            g.lvl_applied_at  = GetTickCount64();
        }
        log_line("CHOICE", "applied the host's %s choice: option %u/%u ('%s')",
                 kind_name(kind), want, count, mine);
    } else {
        log_line("CHOICE", "!! failed to apply the host's %s choice %u",
                 kind_name(kind), want);
    }
}

} // namespace

// ---------------------------------------------------------------------------

// THE SHOP LEVEL-UP'S OPTIONS. LevelUpScreen::init (sub_14037A290, this,
// CatData*, std::function) rolls them, and "from the cat alone" held until an
// item made them random: with the dice on, on 2026-11-05 the two screens offered
// four different options each and the friend's pick was not on the host's. So
// the host's init, for a shop level-up, sends the simulation stream as it starts,
// and the client's init for it starts from that same stream.
constexpr uintptr_t kRva_LevelInit = 0x37A290;
const uint8_t kLevelInitPrologue[8] = { 0x48, 0x8B, 0xC4, 0x4C, 0x89, 0x40, 0x18, 0x48 };
using fn_lvl_init = void* (__fastcall*)(void*, void*, void*);

void* __fastcall lvl_init(void* screen, void* cat, void* fn) {
    uint64_t* s = rng_global_stream();
    if (s && g.on && net_active()) {
        if (!g.is_client && g.shop_bought) {
            // The cat before this init raises its level and a stat: the
            // client's copy had the raise already, from the host's cat push,
            // and its own screen raised it again -- a level apart, other options
            // (2026-11-05: level 3 here, 4 there).
            CatDataMsg pm{};
            if (catsync_snapshot(cat, pm)) net_send_catpre(pm);
            free(pm.data);
            for (uint32_t h = 0; h < 2; ++h) {
                ChoiceMsg m{};
                m.kind      = kChoiceShopRng;
                m.index     = h;
                m.node_seed = s[h * 2];
                m.cat       = s[h * 2 + 1];
                net_send_choice(m);
            }
            log_line("CHOICE", "-> the stream this shop level-up rolls from, for the other player's screen");
        } else if (g.is_client && g.shop_rng_have == 3 && g.shop_open_uid && cat &&
                   *(const uint64_t*)cat == g.shop_open_uid) {
            // Only the shop level-up it was sent for: a battle's own level-up
            // rolls from the stream lockstep keeps, and must not be touched.
            uint64_t key = 0;
            mem_read((const uint8_t*)cat + 0xC48, &key, sizeof(key));
            if (g.pre_data && g.pre_id == key) {
                CatDataMsg pm{};
                pm.id   = g.pre_id;
                pm.size = g.pre_size;
                pm.hash = g.pre_hash;
                pm.data = g.pre_data;
                catsync_apply_now(pm, "as the host had it before this level-up");
            }
            free(g.pre_data);
            g.pre_data = nullptr;
            memcpy(s, g.shop_rng, sizeof(g.shop_rng));
            g.shop_rng_have = 0;
            g.shop_open_uid = 0;
            log_line("CHOICE", "this shop level-up rolls from the host's stream -- the same options as the host's");
        }
    }
    return ((fn_lvl_init)g.o_lvl_init)(screen, cat, fn);
}

// THE REROLL. LevelUpScreen::Reroll (sub_140383FE0, this), the reroll button's
// lambda (init's lambda_3, vtable 0xF13E58, _Do_call 0x387450) and nothing
// else: it takes one of +0xE4's rerolls and rolls the options again from the
// global stream. The cat's owner rolls; the other screen rolls with it, from
// the stream the owner rolled from, and its own button does nothing
// (2026-11-09: the d6 rerolled each screen on its own).
constexpr uintptr_t kRva_LevelReroll = 0x383FE0;
const uint8_t kRerollPrologue[10] = { 0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18 };
constexpr uintptr_t kLvl_Rerolls = 0xE4;
using fn_reroll = void (__fastcall*)(void*);

void __fastcall lvl_reroll(void* screen) {
    if (!g.on || !net_active() || g.injecting || !screen)
        return ((fn_reroll)g.o_reroll)(screen);
    const uint64_t cat  = screen_cat(screen, kLvl_Cat);
    const bool     mine = lockstep_cat_mine(cat);
    int32_t left = 0;
    mem_read((const uint8_t*)screen + kLvl_Rerolls, &left, sizeof(left));
    {
        Guard guard;
        const bool nobody_there = !g.is_client && cat != g.client_open_cat &&
                                  GetTickCount64() - g.screen_at >= State::kOpenWaitMs;
        if (!mine && !nobody_there && cat != g.released_cat) {
            ++g.swallowed;
            log_line("CHOICE", "suppressed a local reroll -- cat %016llx belongs to the other"
                               " player, whose roll plays here", (unsigned long long)cat);
            return;
        }
    }
    uint64_t* s = rng_global_stream();
    // A host's cat given back to this client to finish: the host's screen is
    // gone, there is nobody to roll with.
    if (s && cat && left > 0 && !(g.is_client && !mine)) {
        const uint32_t seq = ++g.reroll_seq;
        for (uint32_t h = 0; h < 2; ++h) {
            ChoiceMsg m{};
            m.kind      = kChoiceReroll;
            m.index     = h;
            m.count     = seq;
            m.node_seed = s[h * 2];
            m.cat       = s[h * 2 + 1];
            _snprintf_s(m.name, sizeof(m.name), _TRUNCATE, "%016llx", (unsigned long long)cat);
            net_send_choice(m);
        }
        log_line("CHOICE", "-> reroll #%u of the level-up for cat %016llx (%d left before it)",
                 seq, (unsigned long long)cat, left);
    }
    ((fn_reroll)g.o_reroll)(screen);
}

// The owner's slot, onto the pick that is sent when the screen closes.
void __fastcall repl_call(void* impl, int32_t* slot) {
    if (g.on && !g.injecting && impl && slot && *slot >= 0 && *slot < 0xFFFF) {
        void* screen = nullptr;
        mem_read((const uint8_t*)impl + 8, &screen, sizeof(screen));
        Guard guard;
        if (g.lvl_pick_have && g.lvl_pick_screen == screen) {
            g.lvl_pick.aux = (g.lvl_pick.aux & 0xFFFF) | ((uint32_t)(*slot + 1) << 16);
            log_line("CHOICE", "level-up passive '%s' replaces slot %d -- the other screen"
                               " replaces the same", g.lvl_pick.name, *slot - 100);
        }
    }
    ((fn_repl_call)g.o_repl_call)(impl, slot);
}

// Not built for a pick that carries its slot: inject_level runs its callback.
void* __fastcall repl_panel(void* a, void* b, void* c, void* d, void* e, void* f, void* h, void* i) {
    if (g.injecting && g.repl_want >= 0) {
        g.repl_due = true;
        return nullptr;
    }
    return ((fn_repl_panel)g.o_repl_panel)(a, b, c, d, e, f, h, i);
}

namespace {
// The other player's reroll for this screen's cat, if one is due. Guard held.
void apply_rerolls(void* screen, uint64_t cat) {
    const uint64_t now = GetTickCount64();
    while (g.reroll_count) {
        State::Reroll& r = g.rerolls[0];
        if (r.have != 3 && now - r.at < 5000) return;       // its other half is on the way
        if (r.have == 3 && r.cat != cat && now - r.at < 120000) return;   // another cat's screen
        if (r.have == 3 && r.cat == cat && g.o_reroll) {
            uint64_t* s = rng_global_stream();
            if (s) {
                const bool same = memcmp(s, r.s, sizeof(r.s)) == 0;
                memcpy(s, r.s, sizeof(r.s));
                g.injecting = true;
                ((fn_reroll)g.o_reroll)(screen);
                g.injecting = false;
                ++g.applied;
                char opts[192] = {};
                uint8_t* begin = nullptr;
                uint32_t count = 0;
                size_t at = 0;
                if (read_options(screen, kLvl_OptBegin, kLvl_OptEnd, begin, count))
                    for (uint32_t i = 0; i < count; ++i) {
                        char nm[48] = {};
                        option_name(kChoiceLevelUp, begin + (uintptr_t)i * kOptStride, nm, sizeof(nm));
                        at += _snprintf_s(opts + at, sizeof(opts) - at, _TRUNCATE, "%s%s", i ? ", " : "", nm);
                    }
                log_line("CHOICE", "<- the other player's reroll #%u for cat %016llx played here%s (%s)",
                         r.seq, (unsigned long long)cat,
                         same ? "" : ", from their stream", opts);
            }
        } else {
            log_line("CHOICE", "!! a reroll for cat %016llx never found its screen -- dropped",
                     (unsigned long long)r.cat);
        }
        memmove(&g.rerolls[0], &g.rerolls[1], sizeof(g.rerolls[0]) * (g.reroll_count - 1));
        --g.reroll_count;
    }
}
} // namespace

void choice_on_catpre(const CatDataMsg& m) {
    if (!g.is_client || !m.data || !m.size) return;
    free(g.pre_data);
    g.pre_data = (uint8_t*)malloc(m.size);
    if (!g.pre_data) return;
    memcpy(g.pre_data, m.data, m.size);
    g.pre_size = m.size;
    g.pre_id   = m.id;
    g.pre_hash = m.hash;
}

void choice_set_base(uintptr_t base) {
    g.base = base;
    if (!g.event_next_hooked) {
        g.event_next_hooked = install_event_next(base);
        if (!g.event_next_hooked)
            log_line("CHOICE", "!! event result button hooks unavailable; each player advances locally");
    }
    if (!g.o_lvl_init) {
        void* li = (void*)(base + kRva_LevelInit);
        if (memcmp(li, kLevelInitPrologue, 8) != 0 ||
            MH_CreateHook(li, (void*)&lvl_init, &g.o_lvl_init) != MH_OK ||
            MH_EnableHook(li) != MH_OK) {
            g.o_lvl_init = nullptr;
            log_line("CHOICE", "!! the level-up screen's init moved -- a shop level-up may offer"
                               " different options on the two screens");
        }
    }
    if (!g.o_reroll) {
        void* rr = (void*)(base + kRva_LevelReroll);
        if (memcmp(rr, kRerollPrologue, sizeof(kRerollPrologue)) != 0 ||
            MH_CreateHook(rr, (void*)&lvl_reroll, &g.o_reroll) != MH_OK ||
            MH_EnableHook(rr) != MH_OK) {
            g.o_reroll = nullptr;
            log_line("CHOICE", "!! the level-up reroll moved -- each player's reroll stays on"
                               " their own screen");
        }
    }
    if (!g.o_repl_call) {
        void* rc = (void*)(base + kRva_ReplCall);
        void* rp = (void*)(base + kRva_ReplPanel);
        if (memcmp(rc, kReplCallPrologue, sizeof(kReplCallPrologue)) != 0 ||
            memcmp(rp, kReplPanelPrologue, sizeof(kReplPanelPrologue)) != 0 ||
            MH_CreateHook(rc, (void*)&repl_call, &g.o_repl_call) != MH_OK ||
            MH_CreateHook(rp, (void*)&repl_panel, &g.o_repl_panel) != MH_OK ||
            MH_EnableHook(rc) != MH_OK || MH_EnableHook(rp) != MH_OK) {
            g.o_repl_call = nullptr;
            log_line("CHOICE", "!! the passive replace panel moved -- it opens on both screens"
                               " and the other player picks their own slot");
        }
    }
    g.resolved = false;
    g.evt_commit = nullptr;
    g.lvl_click  = nullptr;

    // An armed client that cannot inject is worse than a desync: it swallows
    // clicks it has no way to replace and the screen is permanently dead with
    // nothing to time out. So both call targets must resolve or the whole
    // feature disarms.
    const uintptr_t evt = addr_of(T_EventChoice);
    const uintptr_t lvl = addr_of_call(C_LevelUpClick);
    if (!evt || !lvl) {
        log_line("CHOICE", "!! %s did not resolve by signature"
                           " -- choice replication is OFF",
                 !evt ? "WorldEvent option commit" : "LevelUpScreen button click");
        return;
    }
    g.evt_commit = (fn_cap)evt;
    g.lvl_click  = (fn_cap)lvl;
    g.resolved = true;

    // Optional: without these the host picks a shop level-up, as it always did.
    watch_shop(base);
    g.level_open = nullptr;
    if (prologue_is(base + kRva_LevelOpen,  "\x48\x89\x5C\x24\x10\x4C\x89\x44", 8) &&
        prologue_is(base + kRva_SceneTop,   "\x40\x57\x48\x83\xEC\x20\x80\xB9", 8) &&
        prologue_is(base + kRva_CatVecCopy, "\x48\x89\x5C\x24\x08\x48\x89\x74", 8)) {
        g.vec_copy   = (fn_vec_copy)(base + kRva_CatVecCopy);
        g.scene_top  = (fn_scene_top)(base + kRva_SceneTop);
        g.level_open = (fn_level_open)(base + kRva_LevelOpen);
    } else {
        log_line("CHOICE", "!! the level-up screen functions moved -- a shop level-up"
                           " opens on the host only");
    }
}

void choice_init() {
    if (!g.cs_ready) { InitializeCriticalSection(&g.cs); g.cs_ready = true; }
    g.on          = tune::kChoice;
    g.is_client   = (net_role() == NetRole::Client);
    g.world_event = nullptr;
    g.level_screen = nullptr;
    g.said_event = nullptr;
    g.event_cat = 0;
    g.event_next = {};
    g.event_next_picks.clear();
    g.pending[0] = g.pending[1] = false;
    g.injecting = false;
    if (!g.on) { log_line("CHOICE", "choice replication disabled by net_choice = 0"); return; }
    if (g.is_client && !g.resolved) {
        // Refusing is the safe direction. An armed client SWALLOWS every local
        // click on these screens, so one that cannot inject the host's choice
        // would not desync -- it would sit on a dead screen forever with no
        // way to press anything.
        g.on = false;
        log_line("CHOICE", "!! call targets unresolved -- choice replication is OFF."
                           " This peer keeps its own event and level-up clicks; expect"
                           " the two runs to diverge on the first event.");
        return;
    }
    log_line_lvl(LogLevel::Trace, "CHOICE", "armed -- %s",
             g.is_client ? "taking the host's event and level-up choices; local clicks"
                           " on those screens are suppressed"
                         : "publishing this peer's event and level-up choices");
}

void choice_shutdown() {
    if (!g.on) return;
    log_line_lvl(LogLevel::Trace, "CHOICE",
             "done: %u sent, %u applied, %u local click(s) suppressed",
             g.sent, g.applied, g.swallowed);
    g.on = false;
    if (g.cs_ready) { DeleteCriticalSection(&g.cs); g.cs_ready = false; }
}

// --- the world event -------------------------------------------------------

bool choice_on_event_commit(void* cap) {
    if (!g.on || !cap) return true;
    if (g.injecting) return true;           // this is our own injected click

    void* we    = nullptr;
    void* entry = nullptr;
    if (!mem_read((const uint8_t*)cap + 8,  &we,    sizeof(we)))    return true;
    if (!mem_read((const uint8_t*)cap + 16, &entry, sizeof(entry))) return true;

    const uint64_t cat  = screen_cat(we, kEvt_Cat);
    const bool     mine = lockstep_cat_mine(cat);

    Guard guard;
    g.world_event = we;

    uint8_t* begin = nullptr; uint32_t count = 0;
    const bool have = read_options(we, kEvt_OptBegin, kEvt_OptEnd, begin, count);

    if (!mine && cat != g.released_cat) {
        ++g.swallowed;
        log_line("CHOICE", "suppressed a local event click -- cat %016llx belongs to the"
                           " other player", (unsigned long long)cat);
        return false;                        // do NOT run the original
    }

    // The cat's owner: name the index, publish it, then let the click through.
    if (!have) {
        log_line("CHOICE", "!! could not read this event's option array -- the peer will"
                           " not be told which option was picked");
        return true;
    }
    const uintptr_t delta = (uintptr_t)((uint8_t*)entry - begin);
    if (delta % kOptStride || delta / kOptStride >= count) {
        log_line("CHOICE", "!! the chosen option is not an element of this event's array"
                           " -- not publishing");
        return true;
    }

    ChoiceMsg m{};
    m.kind  = kChoiceEvent;
    m.index = (uint32_t)(delta / kOptStride);
    m.count = count;
    m.node_seed = follow_here_seed();
    m.cat   = cat;
    option_name(kChoiceEvent, (const uint8_t*)entry, m.name, sizeof(m.name));
    if (net_send_choice(m)) {
        ++g.sent;
        log_line("CHOICE", "-> event option %u/%u ('%s')", m.index, m.count, m.name);
    }
    return true;
}

void choice_on_event_update(void* world_event) {
    if (!g.on || !world_event) return;

    const uint64_t cat  = screen_cat(world_event, kEvt_Cat);
    const bool     mine = lockstep_cat_mine(cat);

    Guard guard;
    g.world_event = world_event;

    if (g.said_event != world_event && cat) {
        g.said_event = world_event;
        log_line("CHOICE", "event screen for cat %016llx -- %s", (unsigned long long)cat,
                 mine ? "this player picks" : "the other player picks");
    }
    if (cat) g.event_cat = cat;

    if (g.is_client) apply_pending(kChoiceEvent, world_event);
    else if (!mine)  apply_peer_pick(kChoiceEvent, world_event, cat);
    apply_event_next(world_event);
}

// --- the level-up screen ---------------------------------------------------

void send_level_pick(const char* why) {
    if (!g.lvl_pick_have) return;
    g.lvl_pick_have = false;
    g.lvl_pick_screen = nullptr;
    g.lvl_pick_seen = 0;
    const ChoiceMsg& m = g.lvl_pick;
    if (net_send_choice(m)) {
        ++g.sent;
        log_line("CHOICE", "-> level-up option %u/%u (type %u '%s', replace %d), %s",
                 m.index, m.count, m.aux & 0xFFFF, m.name, (int)(m.aux >> 16) - 1, why);
    }
}

bool choice_on_level_select(void* screen, void* opt) {
    if (!g.on || !screen || !opt) return true;
    if (g.injecting) return true;

    const uint64_t cat  = screen_cat(screen, kLvl_Cat);
    const bool     mine = lockstep_cat_mine(cat);

    Guard guard;
    g.level_screen = screen;

    const bool nobody_there = !g.is_client && cat != g.client_open_cat &&
                              GetTickCount64() - g.screen_at >= State::kOpenWaitMs;
    if (nobody_there && !mine)
        log_line("CHOICE", "the client has no level-up screen for cat %016llx -- the"
                           " host picks", (unsigned long long)cat);

    if (!mine && !nobody_there && cat != g.released_cat) {
        ++g.swallowed;
        log_line("CHOICE", "suppressed a local level-up click -- cat %016llx belongs to"
                           " the other player", (unsigned long long)cat);
        return false;
    }
    // The host's cat, given back to finish here: the host has its pick already.
    if (g.is_client && !mine) return true;

    // The option arrives as a COPY (the button callback copy-constructs it
    // through sub_14037BBB0), so the index cannot come from pointer arithmetic
    // the way the event's does. Match on content instead: type plus authored
    // name, which is the same identity the wire carries.
    uint8_t* begin = nullptr; uint32_t count = 0;
    if (!read_options(screen, kLvl_OptBegin, kLvl_OptEnd, begin, count)) {
        log_line("CHOICE", "!! could not read the level-up option array -- the peer will"
                           " not be told which option was picked");
        return true;
    }

    char want_name[48] = {};
    option_name(kChoiceLevelUp, (const uint8_t*)opt, want_name, sizeof(want_name));
    const uint32_t want_type = option_type((const uint8_t*)opt);

    uint32_t found = UINT32_MAX;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* e = begin + (uintptr_t)i * kOptStride;
        if (option_type(e) != want_type) continue;
        char nm[48] = {};
        option_name(kChoiceLevelUp, e, nm, sizeof(nm));
        if (strcmp(nm, want_name) == 0) { found = i; break; }
    }
    if (found == UINT32_MAX) {
        log_line("CHOICE", "!! the chosen level-up option (type %u '%s') matches none of"
                           " the %u on offer -- not publishing",
                 want_type, want_name, count);
        return true;
    }

    // A pick held for another screen: that one closed, so it was taken.
    if (g.lvl_pick_have && (g.lvl_pick_screen != screen || g.lvl_pick.cat != cat)) send_level_pick("its screen is gone");

    ChoiceMsg& m = g.lvl_pick;
    m = ChoiceMsg{};
    m.kind  = kChoiceLevelUp;
    m.index = found;
    m.count = count;
    m.aux   = want_type;
    m.node_seed = follow_here_seed();
    m.cat   = cat;
    memcpy(m.name, want_name, sizeof(m.name));
    g.lvl_pick_screen = screen;
    g.lvl_pick_have   = true;
    g.lvl_pick_seen   = 0;
    log_line("CHOICE", "level-up option %u/%u (type %u '%s') clicked -- sent once its screen closes",
             m.index, m.count, m.aux, m.name);
    return true;
}

bool choice_level_screen_up() {
    return g.level_seen_at && GetTickCount64() - g.level_seen_at < 500;
}
bool choice_level_screen_mine() { return g.level_mine; }

// LevelUpScreen::init (0x37AF6B..0x37AF8B) binds opt0..opt3
// in the movie at +0xB0. Dim those anchor nodes, so the complete card (title,
// icon, cost and description) stays readable and the rest of the screen stays
// bright. Node colour is the same mul/add RGBA transform used by classpick.
static void dim_level_options(void* screen, bool dim) {
    if (!g.base) return;
    void* movie = nullptr;
    void* nodes = nullptr;
    if (!mem_read((uint8_t*)screen + 0xB0, &movie, sizeof(movie)) || !movie ||
        !mem_read((uint8_t*)movie + 0x38, &nodes, sizeof(nodes)) || !nodes) return;
    constexpr float kDim = 0.60f;
    struct InlineName { char text[16]; uint64_t length, capacity; };
    using FindNode = void* (__fastcall*)(void*, const void*);
    for (int i = 0; i < 4; ++i) {
        InlineName name{{'o','p','t',char('0'+i),0}, 4, 15};
        void* node = nullptr;
        __try { node = ((FindNode)(g.base + 0x5A100))(nodes, &name); }
        __except (EXCEPTION_EXECUTE_HANDLER) { node = nullptr; }
        float colour[8]{};
        if (!node || !mem_read((uint8_t*)node + 0x78, colour, sizeof(colour))) continue;
        // Leave native animations alone, and only undo our own tint.
        const bool plain = (colour[0] == 1.0f || colour[0] == kDim) &&
                           colour[0] == colour[1] && colour[0] == colour[2] &&
                           colour[4] == 0.0f && colour[5] == 0.0f && colour[6] == 0.0f;
        const float want = dim ? kDim : 1.0f;
        if (!plain || colour[0] == want) continue;
        colour[0] = colour[1] = colour[2] = want;
        mem_write((uint8_t*)node + 0x78, colour, sizeof(float) * 3);
    }
}

void choice_on_level_update(void* level_screen) {
    if (!g.on || !level_screen) return;
    g.level_seen_at = GetTickCount64();

    const uint64_t cat  = screen_cat(level_screen, kLvl_Cat);
    const bool     mine = lockstep_cat_mine(cat);
    g.level_mine = mine;

    Guard guard;
    g.level_screen = level_screen;

    uint8_t committed = 0;
    mem_read((const uint8_t*)level_screen + kLvl_Committed, &committed, 1);

    if (g.lvl_pick_have && g.lvl_pick_screen == level_screen && g.lvl_pick.cat == cat) {
        if (committed) {
            g.lvl_pick_seen = GetTickCount64();
        } else if (g.lvl_pick_seen) {
            // Taken and then given back: the replace panel cancelled.
            g.lvl_pick_have = false;
            g.lvl_pick_seen = 0;
            log_line("CHOICE", "level-up option '%s' given back (replace cancelled) -- not sent",
                     g.lvl_pick.name);
        }
    } else if (!committed && g.lvl_pick_have &&
             (g.lvl_pick_screen != level_screen || g.lvl_pick.cat != cat))
        send_level_pick("its screen is gone");

    // Cleared on commit, not compared alone: the next cat's screen can be
    // allocated at the same address.
    if (committed) {
        g.said_screen = nullptr;
    } else if (g.said_screen != level_screen) {
        g.said_screen = level_screen;
        g.screen_at   = GetTickCount64();
        // At once, not a minute on: the same cat's next level-up -- bought in
        // the shop a minute after a fight's -- was taken for its panel coming
        // back, handed to the friend, and the screen hung with the host's pick
        // on top (2026-11-14).
        if (g.is_client && !mine && cat && cat == g.lvl_applied_cat &&
            g.screen_at - g.lvl_applied_at < 10000) {
            g.released_cat    = cat;
            g.lvl_applied_cat = 0;
            log_line("CHOICE", "the host's pick for cat %016llx came back to its options here (a"
                               " passive's replace panel) -- this screen is this player's to finish",
                     (unsigned long long)cat);
        }
        char opts[192] = {};
        {
            uint8_t* begin = nullptr;
            uint32_t count = 0;
            size_t at = 0;
            if (read_options(level_screen, kLvl_OptBegin, kLvl_OptEnd, begin, count))
                for (uint32_t i = 0; i < count; ++i) {
                    char nm[48] = {};
                    option_name(kChoiceLevelUp, begin + (uintptr_t)i * kOptStride, nm, sizeof(nm));
                    at += _snprintf_s(opts + at, sizeof(opts) - at, _TRUNCATE, "%s%s", i ? ", " : "", nm);
                }
        }
        log_line("CHOICE", "level-up screen for cat %016llx -- %s (%s)", (unsigned long long)cat,
                 mine ? "this player picks" : "the other player picks", opts);
        if (!g.is_client && g.shop_bought) {
            g.shop_bought = false;
            ChoiceMsg m{};
            m.kind = kChoiceShop;
            m.cat  = cat;
            m.node_seed = follow_here_seed();
            net_send_choice(m);
        }
        if (g.is_client && mine) {
            ChoiceMsg m{};
            m.kind = kChoiceOpen;
            m.cat  = cat;
            net_send_choice(m);
        }
    }

    // Mirror select_option's ownership gate, including the existing hand-back
    // and host fallback when the other player has no screen for this cat.
    const bool host_fallback = !g.is_client && cat != g.client_open_cat &&
                              GetTickCount64() - g.screen_at >= State::kOpenWaitMs;
    dim_level_options(level_screen, net_active() && net_peer_count() >= 2 && cat &&
                      !mine && !host_fallback && cat != g.released_cat);

    if (!mine && !committed) apply_rerolls(level_screen, cat);

    if (!g.is_client) {
        if (!mine && !committed) apply_peer_pick(kChoiceLevelUp, level_screen, cat);
        return;
    }

    // A choice for the cat on the next screen is not due yet. This peer can get
    // there behind the host now that some of the screens are its own to finish.
    if (g.pending[kChoiceLevelUp] && g.pending_cat && g.pending_cat != cat) return;

    // select_option no-ops once LevelUpScreen+792 is set, so injecting into a
    // screen that already committed would be swallowed by the GAME rather than
    // by us -- silently. Drop the held choice instead, and say so.
    if (committed) {
        if (g.pending[kChoiceLevelUp]) {
            log_line("CHOICE", "!! a level-up choice arrived for a screen that has already"
                               " committed -- dropping it");
            g.pending[kChoiceLevelUp] = false;
        }
        return;
    }
    apply_pending(kChoiceLevelUp, level_screen);
}

// --- a level-up bought in a shop -------------------------------------------

void choice_on_shop_level() {
    if (!g.on || g.is_client) return;
    Guard guard;
    g.shop_bought = true;
}

void choice_pump() {
    // This player's level-up pick, once its screen has stopped updating.
    if (g.on && g.lvl_pick_have && g.lvl_pick_seen &&
        GetTickCount64() - g.lvl_pick_seen > 300) {
        Guard guard;
        send_level_pick("its screen closed");
    }
    if (!g.on || !g.is_client || !g.shop_cat || !g.level_open) return;
    Guard guard;
    if (g.shop_seed != g.here_seed) return;     // still on the way to that shop
    if (invsync_screen_open() && GetTickCount64() - g.shop_at < State::kShopHoldMs) return;

    void* scene = transition_scene();
    if (!scene) return;

    const uint64_t id = g.shop_cat;
    g.shop_cat = 0;
    g.shop_open_uid = id;
    g.lvl_applied_cat = 0;   // a new screen, not the last one coming back
    void* cat  = catsync_cat_by_uid(id);
    void* shop = g_shop;
    if (cat && shop && safe_open_level(scene, cat, shop))
        log_line("CHOICE", "opened the host's shop level-up for cat %016llx",
                 (unsigned long long)id);
    else {
        log_line("CHOICE", "!! could not open the shop level-up for cat %016llx (cat %p,"
                           " shop %p) -- the host will pick it",
                 (unsigned long long)id, cat, shop);
        ChoiceMsg none{};           // takes back the kChoiceOpen, so the host stops waiting
        none.kind = kChoiceOpen;
        net_send_choice(none);
    }
}

// --- receiving -------------------------------------------------------------

void choice_on_message(const ChoiceMsg& m, uint8_t from) {
    if (m.kind == kChoiceNode) { follow_on_vote(m, from); return; }   // the map's, not ours
    if (classpick_on_message(m, from)) return;                   // the class chooser's
    if (cutscene_on_message(m)) return;                          // a cutscene's
    if (peerlog_on_choice(m)) return;                            // a request for the log
    if (startrun_on_message(m)) return;                          // the host setting off
    if (house_on_choice(m, from)) return;                        // a House cat moved
    if (!g.on) return;
    Guard guard;

    if (m.kind == kChoiceEventNext) {
        if (!event_next_online() || !m.node_seed || !m.name[0] || m.index > kMaxEventRewards ||
            from == kNoPeer || from == net_self() || was_skipped(m.node_seed)) return;
        const auto duplicate = std::find_if(g.event_next_picks.begin(), g.event_next_picks.end(),
            [&](const EventNextPick& p) {
                return p.from == from && p.msg.node_seed == m.node_seed && p.msg.cat == m.cat &&
                       p.msg.index == m.index && strcmp(p.msg.name, m.name) == 0;
            });
        if (duplicate != g.event_next_picks.end()) return;
        if (g.event_next_picks.size() >= 32) {
            log_line("CHOICE", "!! event next queue full; dropping '%s'", m.name);
            return;
        }
        g.event_next_picks.push_back({m, from});
        return;
    }

    if (m.kind == kChoiceOpen) {
        if (!g.is_client) g.client_open_cat = m.cat;
        return;
    }
    if (m.kind == kChoiceReroll) {
        const uint64_t cat = strtoull(m.name, nullptr, 16);
        if (!cat || m.index > 1) return;
        State::Reroll* r = nullptr;
        for (uint32_t i = 0; i < g.reroll_count; ++i)
            if (g.rerolls[i].cat == cat && g.rerolls[i].seq == m.count) r = &g.rerolls[i];
        if (!r) {
            if (g.reroll_count >= State::kMaxRerolls) {
                log_line("CHOICE", "!! %u rerolls already held -- dropping one for cat %016llx",
                         g.reroll_count, (unsigned long long)cat);
                return;
            }
            r = &g.rerolls[g.reroll_count++];
            *r = State::Reroll{};
            r->cat = cat;
            r->seq = m.count;
            r->at  = GetTickCount64();
        }
        r->s[m.index * 2]     = m.node_seed;
        r->s[m.index * 2 + 1] = m.cat;
        r->have |= (uint8_t)(1u << m.index);
        if (r->have == 3)
            log_line("CHOICE", "<- the other player rerolled the level-up for cat %016llx (#%u)",
                     (unsigned long long)cat, m.count);
        return;
    }
    if (m.kind == kChoiceShopRng) {
        if (g.is_client && m.index < 2) {
            if (m.index == 0) g.shop_rng_have = 0;
            g.shop_rng[m.index * 2]     = m.node_seed;
            g.shop_rng[m.index * 2 + 1] = m.cat;
            g.shop_rng_have |= (uint8_t)(1u << m.index);
        }
        return;
    }
    if (m.kind == kChoiceShop) {
        if (g.is_client) {
            g.shop_cat  = m.cat;
            g.shop_seed = m.node_seed;
            g.shop_at   = GetTickCount64();
            // Said now, not when the screen is up, so the host waits for the
            // player however long the inventory stays open.
            if (lockstep_cat_mine(m.cat)) {
                ChoiceMsg open{};
                open.kind = kChoiceOpen;
                open.cat  = m.cat;
                net_send_choice(open);
            }
        }
        return;
    }
    const uint8_t kind = (m.kind == kChoiceLevelUp) ? kChoiceLevelUp : kChoiceEvent;

    if (!g.is_client) {
        if (g.pick_count >= State::kMaxPicks) {
            log_line("CHOICE", "!! %u picks already held -- dropping the %s choice for"
                               " cat %016llx", g.pick_count, kind_name(kind),
                     (unsigned long long)m.cat);
            return;
        }
        State::PeerPick& p = g.picks[g.pick_count++];
        p.kind  = kind;
        p.cat   = m.cat;
        p.index = m.index;
        p.count = m.count;
        p.aux   = m.aux;
        memcpy(p.name, m.name, sizeof(p.name));
        p.name[sizeof(p.name) - 1] = '\0';
        log_line("CHOICE", "<- the client chose %s option %u/%u ('%s') for cat %016llx",
                 kind_name(kind), m.index, m.count, p.name, (unsigned long long)m.cat);
        return;
    }

    // A choice for a node mgmp_follow already gave up on. Refusing it here is
    // the other half of choice_on_node_skipped: that one catches the choice
    // that was already held when the node was discarded, this one catches the
    // choice that arrives afterwards. Holding it would block the next real
    // choice and eventually land on the wrong screen.
    if (was_skipped(m.node_seed)) {
        log_line("CHOICE", "!! a %s choice arrived for node %016llx, which this peer"
                           " passed over without entering -- refusing it. The host"
                           " resolved that node and this peer did not.",
                 kind_name(kind), (unsigned long long)m.node_seed);
        return;
    }

    if (g.pending[kind])
        log_line("CHOICE", "!! a %s choice was still held when another arrived --"
                           " the older one (option %u) is dropped",
                 kind_name(kind), g.pending_index[kind]);

    g.pending[kind]        = true;
    g.pending_seed[kind]   = m.node_seed;
    g.pending_index[kind]  = m.index;
    g.pending_count[kind]  = m.count;
    g.pending_aux[kind]    = m.aux;
    g.pending_warned[kind] = false;
    if (kind == kChoiceLevelUp) g.pending_cat = m.cat;
    memcpy(g.pending_name[kind], m.name, sizeof(g.pending_name[kind]));
    g.pending_name[kind][sizeof(g.pending_name[kind]) - 1] = '\0';

    log_line("CHOICE", "<- host chose %s option %u/%u ('%s') on node %016llx",
             kind_name(kind), m.index, m.count, g.pending_name[kind],
             (unsigned long long)m.node_seed);

    // Apply immediately if the screen is already up; otherwise the update tick
    // takes it. Doing it here too is what makes the common case land in the
    // same frame the message arrived. A level-up waits for the tick, which knows
    // which cat the screen is for.
    if (kind == kChoiceEvent && g.world_event) apply_pending(kind, g.world_event);
}

void choice_on_node_entered(uint64_t node_seed) {
    if (!g.on) return;
    Guard guard;
    if (g.here_seed != node_seed) clear_event_next_for_node(g.here_seed);
    g.here_seed = node_seed;
    g.event_next = {};
    g.said_event = nullptr;
    g.event_cat = 0;

    // The cached screens belong to the node just left. Clearing them is not
    // tidiness: choice_on_message applies straight into whichever pointer is
    // held, so a stale one is both a wrong screen and a possible dead object.
    // The update ticks re-cache a live pointer on their very next frame.
    g.world_event  = nullptr;
    g.level_screen = nullptr;
    g_shop         = nullptr;
    g.pick_count   = 0;
    g.released_cat = 0;
    g.client_open_cat = 0;
    g.shop_bought  = false;
    if (g.shop_seed != node_seed) g.shop_cat = 0;

    // A choice already waiting for THIS node becomes due the moment we arrive.
    // Re-arm the "holding" line so the next one is reported afresh rather than
    // suppressed by a warning about the node we just left.
    for (uint8_t kind = 0; kind < 2; ++kind)
        if (g.pending[kind] && g.pending_seed[kind] == node_seed)
            g.pending_warned[kind] = false;
}

void choice_on_node_skipped(uint64_t node_seed) {
    if (!g.on || !node_seed) return;
    Guard guard;
    remember_skipped(node_seed);
    clear_event_next_for_node(node_seed);

    for (uint8_t kind = 0; kind < 2; ++kind) {
        if (!g.pending[kind] || g.pending_seed[kind] != node_seed) continue;
        log_line("CHOICE", "!! node %016llx was passed over without this peer"
                           " entering it, and a %s choice for it (option %u '%s') was"
                           " still held -- DROPPING it rather than letting it surface"
                           " on a later node. The host resolved that node and this"
                           " peer did not: the two runs have diverged.",
                 (unsigned long long)node_seed, kind_name(kind),
                 g.pending_index[kind], g.pending_name[kind]);
        g.pending[kind]        = false;
        g.pending_warned[kind] = false;
    }
}

} // namespace mgmp
