#include "mgmp_house.h"
#include "mgmp_classpick.h"
#include "mgmp_session.h"
#include "mgmp_lockstep.h"
#include "mgmp_catsync.h"
#include "mgmp_invsync.h"
#include "mgmp_net.h"
#include "mgmp_mem.h"
#include "mgmp_log.h"
#include "mgmp_resolve.h"
#include "mgmp_follow.h"
#include "mgmp_startrun.h"
#include "mgmp_rng.h"
#include "mgmp_leave.h"
#include "mgmp_savefile.h"
#include "mgmp_combatlock.h"
#include "MinHook.h"

#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <intrin.h>

namespace mgmp {
void follow_embark();   // below, outside this file's anonymous namespace
namespace {

// Read off Mewgenics.exe 1.1.21239 on 2026-11-03, statically; nothing here has
// been watched running yet, so every hook checks the slot it replaces.
//
// ClassTagBox::update (vtable 0xEE2130, slot 11) runs every frame for every
// collar while the chooser is up, which is how the chooser is found and how its
// going away is seen. Its click, std::function _Do_call at 0xEE2010+0x10, goes
// straight to sub_1401405A0(ClassTagBox*): a free collar goes on the cat
// ClassChooser+0xD0 names and sub_1400BDC70 writes the class into its CatData.
// The embark button's _Do_call (0xEE2250+0x10) asks POPUP_TRY_EMBARK_COLORLESS
// when a cat has no collar and starts the run otherwise.
constexpr uintptr_t kRva_TagTickSlot   = 0xEE2130 + 11 * 8;
constexpr uintptr_t kRva_TagTick       = 0x1402A0;
constexpr uintptr_t kRva_TagClickSlot  = 0xEE2010 + 2 * 8;
constexpr uintptr_t kRva_TagClickCall  = 0x144520;
constexpr uintptr_t kRva_EmbarkSlot    = 0xEE2250 + 2 * 8;
constexpr uintptr_t kRva_Embark        = 0x141E40;
constexpr uintptr_t kRva_TagClick      = 0x1405A0;
const uint8_t kTagClickPrologue[8]     = { 0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41 };

constexpr uintptr_t kTag_Chooser   = 0x38;   // ClassChooser*
constexpr uintptr_t kTag_Class     = 0x58;   // std::string, "Fighter"
constexpr uintptr_t kTag_Cat       = 0x90;   // the cat key wearing it, -1 when free
constexpr uintptr_t kCh_TagCount   = 0x9C;   // u32
constexpr uintptr_t kCh_Tags       = 0xA0;   // ClassTagBox**
constexpr uintptr_t kCh_CopyBegin  = 0xB8;   // std::vector<CatData>, the cats as they came
constexpr uintptr_t kCh_CopyEnd    = 0xC0;
constexpr uintptr_t kCh_Current    = 0xD0;   // the key of the cat on screen
constexpr uintptr_t kCat_Size      = 0xC58;
constexpr uintptr_t kCat_Uid       = 0x00;   // the id the owner table uses
constexpr uintptr_t kCat_Name      = 0x18;   // std::wstring
constexpr uintptr_t kCat_Key       = 0xC48;  // the registry key MewDirector's run list holds

// THE ITEMS. sub_1400CA2E0(CatData*, Item*, list, 0) is what the inventory
// screen's drop calls for an item out of the bag or the storage: it puts the
// item in its slot, takes it off both of the Inventory's lists, and puts what
// the slot held back on list `list`. The Inventory is the global at 0x13C7560,
// its lists std::list heads at +0x40 (the bag, 0) and +0x80 (the storage, 1),
// an Item at node+0x18 with its id at +0 and its key at +8. sub_1402E0030(Item*)
// is its slot kind, 0-4 head, face, neck, weapon, trinket, 5 a learned ability;
// sub_1400C4980(CatData*, kind) is true when that slot is locked. Equipped items
// are CatData+0x9B0 + kind * 0x60, the same Item layout.
constexpr uintptr_t kRva_Inventory  = 0x13C7560;
constexpr uintptr_t kRva_Equip      = 0xCA2E0;
constexpr uintptr_t kRva_ItemKind   = 0x2E0030;
constexpr uintptr_t kRva_SlotLocked = 0xC4980;
// sub_1400CA510(CatData*, Item*, list, bool): finds the slot wearing that item
// (by id) and takes it off onto list `list` -- the inventory screen's drop of a
// worn item back onto the bag or the storage.
constexpr uintptr_t kRva_Unequip    = 0xCA510;
const uint8_t kUnequipPrologue[8] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74 };
constexpr uint8_t   kUnequipList    = 1;   // the storage: a thing taken off stays home
const uint8_t kEquipPrologue[8]  = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C };
const uint8_t kKindPrologue[8]   = { 0x48, 0x89, 0x5C, 0x24, 0x10, 0x57, 0x48, 0x81 };
const uint8_t kLockedPrologue[8] = { 0x89, 0x54, 0x24, 0x10, 0x55, 0x53, 0x56, 0x57 };
constexpr uintptr_t kInv_List[2]  = { 0x40, 0x80 };
constexpr uintptr_t kNode_Item    = 0x18;
constexpr uintptr_t kItem_Key     = 0x08;     // std::string
constexpr uintptr_t kCat_Slots    = 0x9B0;
constexpr uintptr_t kSlot_Stride  = 0x60;
constexpr uint64_t  kScanMs       = 250;
// CatStats, seven int32 -- str, dex, con, int, spd, cha, lck. SerializeCatData
// writes three in a row through sub_14022F040: the base at +0x6F0, what
// level-ups add at +0x70C (LevelUpScreen::select_option's), and +0x728. A fresh
// cat's +0x70C is all zero -- that is what the menu showed on 2026-11-04 -- so a
// cat's stats are the first two summed.
constexpr uintptr_t kCat_Stats      = 0x6F0;
// MUTATIONS. The cat's tooltip (sub_1400E5500, "HOUSE_CAT_INFO_HAS_MUTATIONS")
// asks sub_1400CB690(cat, out) for them -- the CatData itself, as the battle
// does (0x81BD28, Character+0x88); the tooltip's own +0x8A8 is its object's
// CatData pointer, and +0x8A8 of a CatData is a string (2026-11-05). out is {u32 cap, u32 count,
// u64* parts}, each {u32 slot, u32 id}, and only the parts whose data has an
// effect are in it -- a cat with none gets an empty list and no buffer. The id
// is the part's number in the slot's file of data/mutations/ (700 on, a defect).
constexpr uintptr_t kRva_PartList   = 0xCB690;
const uint8_t kPartListPrologue[8] = { 0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74 };
constexpr uint32_t  kFirstMutation  = 300;
constexpr uintptr_t kCat_StatsBonus = 0x70C;

// THE SECOND SCREEN. Embark commits the chooser's own copies of the cats
// (+0xB8) back to the cats, so an item put on a cat while the chooser is up is
// lost -- taken off the lists, then written over: on 2026-11-04 every item the
// friend put on was gone on the next screen. That next screen is the game's
// inventory, InventoryScreen2 (vtable 0xF13D00), whose update (slot 10,
// 0x34D130) rebuilds which cat wears what from the cats each frame. The friend's
// gear is put on there, from inside that update, as the screen's own drop does.
constexpr uintptr_t kRva_InvScreenSlot = 0xF13D00 + 10 * 8;
constexpr uintptr_t kRva_InvScreenTick = 0x34D130;
constexpr uint64_t  kGearWaitMs = 60000;   // the gear screen has this long to come up

// WHICH CAT. The inventory screen finds its cats as the run does: the keys at
// MewDirector+0x5C0 looked up in the registry at +0x598 by sub_1400D7220
// (registry, key) -> CatData*, the key being CatData+0xC48 (sub_1403B2F30). The
// mod went by CatData+0 from the chooser's copies, and on 2026-11-04 the
// friend's item went on for one cat and showed up on another -- so it goes by
// the key, the screen's own way, and says the name of the cat it found.
constexpr uintptr_t kRva_CatLookup = 0xD7220;
constexpr uintptr_t kDir_Registry  = 0x598;
const uint8_t kLookupPrologue[8] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74 };

constexpr uint64_t kFree        = ~0ull;
constexpr uint64_t kGoneMs      = 500;
constexpr uint64_t kResendMs    = 2000;
constexpr uint64_t kStaleMs     = 6000;
constexpr uint64_t kConfirmRetryMs = 1500;

using fn_this = void* (__fastcall*)(void*, void*, void*, void*);
using fn_click = void (__fastcall*)(void*);
using fn_equip  = bool (__fastcall*)(void*, void*, int, int);
using fn_kind   = int  (__fastcall*)(void*);
using fn_locked = bool (__fastcall*)(void*, int);
using fn_unequip = bool (__fastcall*)(void*, void*, int, int);
using fn_lookup  = void* (__fastcall*)(void*, uint64_t);
using fn_parts   = void* (__fastcall*)(void*, void*);

struct Pick { uint64_t key; uint32_t tag; char name[48]; bool state = false; };
struct Equip { uint64_t key; uint64_t item; uint8_t list; uint8_t kind; char name[48]; bool off; };

struct State {
    fn_this  o_tick   = nullptr;
    fn_this  o_click  = nullptr;
    fn_this  o_embark = nullptr;
    fn_click click    = nullptr;
    fn_equip  equip   = nullptr;
    fn_kind   kind    = nullptr;
    fn_locked locked  = nullptr;
    fn_unequip unequip = nullptr;
    uintptr_t base    = 0;

    void*    chooser  = nullptr;
    uint64_t seen     = 0;

    // host
    void*    claimed_for = nullptr;
    uint32_t cats        = 0;
    uint64_t key[kClassPickCats]   = {};
    uint64_t uid[kClassPickCats]   = {};
    uint8_t  owner[kClassPickCats] = {};
    char     name[kClassPickCats][48] = {};
    uint64_t sent_hash = 0;
    uint64_t sent_at   = 0;
    bool     open_sent = false;
    bool     applying  = false;
    uint64_t said_cat  = 0;
    Pick     queue[8]  = {};
    uint32_t queued    = 0;
    Equip    equips[8] = {};
    uint32_t equipped  = 0;
    uint64_t scanned_at = 0;
    bool     said_screen = false;
    fn_this  o_inv      = nullptr;
    fn_this  o_confirm  = nullptr;
    fn_lookup lookup    = nullptr;
    uint64_t run_tried_at = 0;
    fn_parts parts      = nullptr;
    bool     embark_due = false;        // client: the host embarked; this chooser follows
    void*    embark_for = nullptr;      // ...for this chooser
    struct Gear { bool on; uint64_t cat; uint64_t item; uint8_t list; char name[48]; };
    Gear     gear[64] = {};             // client: the host's gear moves, for its screen
    uint32_t gear_n   = 0;
    void*    embark_closure[3] = {};    // kept: the popup it may ask holds on to it
    uint64_t wear_sent_at = 0;
    void*    embarking = nullptr;       // host: the chooser whose embark went through
    uint64_t embarking_at = 0;
    fn_equip   o_equip_hook   = nullptr;
    fn_unequip o_unequip_hook = nullptr;
    uint64_t mirrored_at = 0;
    uint64_t mut_key[kClassPickCats] = {};      // whose mutations muts[] holds
    char     muts[kClassPickCats][48] = {};
    uint64_t inv_at     = 0;     // the inventory screen's last update
    void*    inv_screen = nullptr;
    ClassCatBadgeView inv_badge{};
    uint64_t inv_badge_at = 0;
    void*    adventure_gear = nullptr;
    void*    run_backpack = nullptr;
    void*    gear_ready_for = nullptr;  // an explicit click before the stage was published
    bool     host_gear_closed = false;   // client: the host left its gear screen
    uint64_t host_gear_closed_at = 0;
    uint8_t  phase      = 0;     // what was last sent: 0 none, 1 collars, 2 gear
    uint64_t chooser_gone_at = 0;
    bool     gear_seen  = false;

    // client
    ClassPickView view, building;
    bool     active   = false;
    uint64_t last_end = 0;
};

State g;

struct RunReady {
    uint64_t id = 0;
    void* screen = nullptr;   // host's instance of this stage
    uint64_t attempted_at = 0;
    uint32_t phase = 0;
    uint32_t count = 0;
    uint32_t total = 0;
    bool transitioning = false;
    bool voted[kNoPeer] = {};
};

RunReady ready;
void* authorized_gear_exit = nullptr;
uint64_t ready_sequence = 0;
CatDataMsg gear_cats[kClassPickCats] = {};
uint32_t gear_cat_count = 0;
uint32_t gear_cat_expected = 0;
bool gear_cats_required = false;
bool gear_cats_applied = false;
bool gear_cats_failed = false;

bool shared_start() { return net_active() && net_peer_count() >= 2; }

void clear_gear_cats() {
    for (uint32_t i = 0; i < gear_cat_count; ++i) {
        free(gear_cats[i].data);
        gear_cats[i] = CatDataMsg{};
    }
    gear_cat_count = 0;
    gear_cat_expected = 0;
}

void publish_ready() {
    uint8_t peers[kMaxPeers];
    if (!net_peer_ids(peers, kMaxPeers)) return;
    ready.total = net_peer_count();
    ready.count = 0;
    for (uint32_t i = 0; i < ready.total; ++i) ready.count += ready.voted[peers[i]];
    ChoiceMsg m{};
    m.kind = kChoiceRunReadyState;
    m.node_seed = ready.id;
    m.index = ready.phase;
    m.count = ready.total;
    m.aux = ready.count;
    net_send_choice(m);
}

void begin_ready(uint32_t phase, void* screen) {
    if ((ready.phase == phase && ready.screen == screen) || !screen) return;
    ready = RunReady{};
    ready.id = ++ready_sequence;
    ready.screen = screen;
    ready.phase = phase;
}

void press_ready(uint32_t phase, void* screen) {
    if (ready.phase != phase || !ready.id) return;
    if (net_role() == NetRole::Host) {
        if (ready.screen != screen) return;
        ready.voted[kHostPeer] = !ready.voted[kHostPeer];
        publish_ready();
        if (ready.voted[kHostPeer])
            log_line("CLASSPICK", "host confirmed %s (%u/%u)", phase == 1 ? "collars" : "gear",
                     ready.count, ready.total);
    } else {
        ChoiceMsg m{};
        m.kind = kChoiceRunReadyVote;
        m.node_seed = ready.id;
        m.index = phase;
        m.aux = !ready.voted[net_self()];
        if (net_send_choice(m)) ready.voted[net_self()] = m.aux != 0;
    }
}

bool take_ready(uint32_t phase, void* screen) {
    if (net_role() != NetRole::Host || !shared_start() || ready.phase != phase ||
        ready.screen != screen || ready.attempted_at || ready.total < 2 ||
        ready.total != net_peer_count() || ready.count != ready.total)
        return false;
    ready.attempted_at = GetTickCount64();
    log_line("CLASSPICK", "every player confirmed %s (%u/%u)",
             phase == 1 ? "collars" : "gear", ready.count, ready.total);
    return true;
}

bool chooser_up() { return g.chooser && GetTickCount64() - g.seen < kGoneMs; }

bool safe_lookup(void* reg, uint64_t key, void** out) {
    __try { *out = g.lookup(reg, key); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Cat `c` of the chooser, as the game has it now. See kRva_CatLookup.
void* run_cat(uint32_t c) {
    if (c >= g.cats || !g.key[c] || !g.lookup) return nullptr;
    void* const* slot = (void* const*)addr_of_data(D_MewDirectorPtr);
    void* dir = nullptr;
    void* reg = nullptr;
    void* cat = nullptr;
    if (!slot || !mem_read(slot, &dir, sizeof(dir)) || !dir ||
        !mem_read((const uint8_t*)dir + kDir_Registry, &reg, sizeof(reg)) || !reg ||
        !safe_lookup(reg, g.key[c], &cat) || !cat)
        return nullptr;
    uint64_t key = 0;
    if (!mem_read((const uint8_t*)cat + kCat_Key, &key, sizeof(key)) || key != g.key[c])
        return nullptr;
    return cat;
}
bool inv_up() { return g.o_inv && GetTickCount64() - g.inv_at < kGoneMs; }
void apply_equips();

bool apply_gear();
bool run_gear();
uint64_t key_of(void* cat);

// The chooser's native continuation commits the party before it invokes the
// callback that opens InventoryScreen2. Apply the host's party before init
// builds the native widgets that refer into each cat's equipment.
constexpr uintptr_t kRva_InvInit = 0x349F70;
// The InventoryScreen2 constructor for adventure preparation, used both when
// the collar chooser completes and when a save resumes directly on gear.
constexpr uintptr_t kRva_AdventureGearInitReturn = 0x399822;
const uint8_t kInvInitHead[] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x10};
using fn_inv_init = void* (__fastcall*)(void*, uint32_t, void*, void*, uint8_t);
fn_inv_init o_inv_init = nullptr;
uint32_t inv_initializing = 0;
uint64_t defense_entry_at = 0;

void* __fastcall inv_init(void* a, uint32_t b, void* c, void* d, uint8_t e) {
    authorized_gear_exit = nullptr;
    const bool defense = defense_entry_at && GetTickCount64() - defense_entry_at < kGearWaitMs;
    defense_entry_at = 0;
    uint32_t node = 0;
    const bool backpack = !defense && (follow_current_node(node) || follow_marker_node(node) ||
                          lockstep_in_battle());
    g.run_backpack = backpack ? a : nullptr;
    void* done = nullptr;
    const bool starts_run = b == 0 && e == 0 && d &&
        mem_read((const uint8_t*)d + 0x38, &done, sizeof(done)) && !done;
    const bool adventure = !backpack && (defense || starts_run ||
        (uintptr_t)_ReturnAddress() == g.base + kRva_AdventureGearInitReturn ||
        (net_role() == NetRole::Host ? g.claimed_for != nullptr : g.embark_due && gear_cats_required));
    g.adventure_gear = adventure ? a : nullptr;
    g.gear_ready_for = nullptr;
    if (adventure && shared_start())
        log_line("CLASSPICK", defense ? "opened the House defense gear screen (explicit entry)"
                                     : "opened the adventure gear screen");
    if (adventure && net_role() != NetRole::Host && g.embark_due && gear_cats_required &&
        !gear_cats_applied && !gear_cats_failed) {
        bool ok = true;
        for (uint32_t i = 0; i < gear_cat_count; ++i)
            ok &= catsync_apply_now(gear_cats[i], "after collars, before the gear screen");
        gear_cats_applied = ok;
        gear_cats_failed = !ok;
        clear_gear_cats();
        if (!ok) log_line("CLASSPICK", "!! could not apply the host's party before the gear screen");
    }
    ++inv_initializing;
    void* result = o_inv_init(a, b, c, d, e);
    --inv_initializing;
    return result;
}

// What the gear screen's sort buttons call after re-sorting (the storage
// grid's sub_14034AA00, then sub_14034B620): the screen built again from the
// data, which is what the client's needs after the host's items moved in it --
// their move alone left the storage short and the cat's slots empty.
constexpr uintptr_t kRva_InvRebuild = 0x34AA00;
constexpr uintptr_t kRva_InvLayout  = 0x34B620;
using fn_screen = void (__fastcall*)(void*);
bool safe_rebuild(void* screen) {
    __try {
        ((fn_screen)(g.base + kRva_InvRebuild))(screen);
        ((fn_screen)(g.base + kRva_InvLayout))(screen);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// InventoryScreen2::done advances the adventure when +0x60 is zero.
bool advances_run(void* screen) {
    if (screen == g.run_backpack) return false;
    uint8_t return_only = 1;
    return screen && mem_read((const uint8_t*)screen + 0x60, &return_only, sizeof(return_only)) &&
           !return_only;
}

constexpr uintptr_t kRva_GearConfirm = 0x34D870;
const uint8_t kGearConfirmHead[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x81};
using fn_gear_confirm = void (__fastcall*)(void*);
fn_gear_confirm o_gear_confirm = nullptr;

void __fastcall gear_confirm(void* screen) {
    if (screen == g.run_backpack) {
        o_gear_confirm(screen);
        return;
    }
    if (shared_start() && screen &&
        (advances_run(screen) || screen == g.adventure_gear ||
         (net_role() == NetRole::Host && g.claimed_for))) {
        g.adventure_gear = screen;
        if (ready.phase != 2 || (net_role() == NetRole::Host && ready.screen != screen)) {
            if (net_role() != NetRole::Host)
                g.gear_ready_for = g.gear_ready_for == screen ? nullptr : screen;
            return;
        }
        if (net_role() == NetRole::Host) {
            if (ready.attempted_at && GetTickCount64() - ready.attempted_at >= kConfirmRetryMs)
                ready.attempted_at = 0;   // retry after a native prompt was dismissed
        }
        if (net_role() == NetRole::Host || !gear_cats_required || gear_cats_applied)
            press_ready(2, screen);
        return;
    }
    // Defense keeps following the host; its native screen has its own callback.
    if (shared_start() && net_role() != NetRole::Host && g.active && g.view.phase == 2) return;
    o_gear_confirm(screen);
}

void dim_slots(void* screen);
void dim_tag(void* tag);
void refresh_inventory_badge(void* screen);

void* __fastcall inv_tick(void* a, void* b, void* c, void* d) {
    invsync_on_screen_tick();
    // Native init calls update before its equipment widgets are finished.
    // Network edits and rebuilds must wait for the first ordinary update.
    if (inv_initializing) return g.o_inv(a, b, c, d);
    g.inv_at = GetTickCount64();
    g.inv_screen = a;
    if (advances_run(a)) g.adventure_gear = a;
    if (net_role() != NetRole::Host) {
        startrun_scene_tick(a);
        if (a == g.adventure_gear && a == g.gear_ready_for && g.active &&
            g.view.phase == 2 && ready.phase == 2 && (!gear_cats_required || gear_cats_applied)) {
            g.gear_ready_for = nullptr;
            press_ready(2, a);
        }
    }
    if (net_role() != NetRole::Host && g.gear_n && apply_gear() && !safe_rebuild(a))
        log_line("CLASSPICK", "!! rebuilding this game's gear screen faulted");
    // Full cat snapshots are only safe before InventoryScreen2::init builds
    // the slots. Ordinary CATDATA remains deferred through this screen.
    // The friend's gear, put on from inside the screen's own update.
    if (net_role() == NetRole::Host && (g.phase == 2 || run_gear()) && g.equipped) {
        apply_equips();
        // The friend's items moved under this screen too: built again, as the
        // client's is (else they showed only at the host's next click).
        if (!safe_rebuild(a)) log_line("CLASSPICK", "!! rebuilding the gear screen faulted");
    }
    if (o_gear_confirm && take_ready(2, a)) {
        authorized_gear_exit = a;
        o_gear_confirm(a);
        return nullptr;
    }
    void* r = g.o_inv(a, b, c, d);
    dim_slots(a);
    refresh_inventory_badge(a);
    if (g.host_gear_closed && net_role() != NetRole::Host) {
        g.host_gear_closed = false;
        // A late word is dropped: left waiting, it shut the friend's next
        // backpack the moment it opened (2026-11-14).
        if (GetTickCount64() - g.host_gear_closed_at < 3000) startrun_gear_closed(a);
    }
    return r;
}

void commit_collars();

void* __fastcall tag_tick(void* a, void* b, void* c, void* d) {
    void* ch = nullptr;
    if (mem_read((const uint8_t*)a + kTag_Chooser, &ch, sizeof(ch)) && ch) {
        g.chooser = ch;
        g.seen    = GetTickCount64();
    }
    void* r = g.o_tick(a, b, c, d);
    dim_tag(a);
    if (net_role() != NetRole::Host) startrun_scene_tick(nullptr);
    else if (g.o_embark && ch == g.claimed_for && g.cats && !g.queued && take_ready(1, ch))
        commit_collars();
    // From inside the chooser's own update: the embark may ask its popup (a cat
    // with no collar), and a popup outside a scene's update faults -- the
    // client did at 0x14077DD5F on 2026-11-05, called from the frame's end.
    ::mgmp::follow_embark();
    return r;
}

void read_wstring(const void* ws, char* out, size_t cap) {
    out[0] = 0;
    uint64_t size = 0, room = 0;
    if (!mem_read((const uint8_t*)ws + 0x10, &size, sizeof(size)) ||
        !mem_read((const uint8_t*)ws + 0x18, &room, sizeof(room)))
        return;
    const void* data = ws;
    if (room > 7 && !mem_read(ws, &data, sizeof(data))) return;
    wchar_t w[48] = {};
    if (size > 47) size = 47;
    if (!data || !mem_read(data, w, (size_t)size * sizeof(wchar_t))) return;
    WideCharToMultiByte(CP_UTF8, 0, w, (int)size, out, (int)cap - 1, nullptr, nullptr);
    out[cap - 1] = 0;
}

uint32_t read_tags(void* ch, void** tags) {
    uint32_t n = 0;
    void**   p = nullptr;
    if (!mem_read((const uint8_t*)ch + kCh_TagCount, &n, sizeof(n)) ||
        !mem_read((const uint8_t*)ch + kCh_Tags, &p, sizeof(p)) || !p)
        return 0;
    if (n > kClassPickTags) n = kClassPickTags;
    return mem_read(p, tags, n * sizeof(void*)) ? n : 0;
}

uint64_t tag_cat(void* tag) {
    uint64_t k = kFree;
    mem_read((const uint8_t*)tag + kTag_Cat, &k, sizeof(k));
    return k;
}

uint64_t current_cat(void* ch) {
    uint64_t k = 0;
    mem_read((const uint8_t*)ch + kCh_Current, &k, sizeof(k));
    return k;
}

int cat_index(uint64_t key) {
    for (uint32_t i = 0; i < g.cats; ++i) if (g.key[i] == key) return (int)i;
    return -1;
}

bool friends_cat(uint64_t key) {
    const int i = cat_index(key);
    return i >= 0 && g.owner[i] != 0;
}

bool vote_on() { return net_active() && net_role() == NetRole::Host && net_peer_count() >= 2; }

// CLIENT, in its own chooser (mgmp_startrun.h): whose cat, by the host's list.
// -1 when the host has not said.
int view_mine(uint64_t key) {
    for (uint32_t i = 0; i < g.view.cats; ++i)
        if (g.view.cat_key[i] == key) return g.view.cat_mine[i] ? 1 : 0;
    return -1;
}

bool client_chooser() { return net_active() && net_role() != NetRole::Host && chooser_up(); }

void send(uint8_t kind, uint32_t index, uint32_t count, uint32_t aux, uint64_t cat,
          const char* name);

// CLIENT: what this cat wears in its own chooser, to the host.
void send_wear(uint64_t key) {
    void* tags[kClassPickTags];
    const uint32_t n = read_tags(g.chooser, tags);
    char cls[48] = {};
    for (uint32_t t = 0; t < n; ++t)
        if (tag_cat(tags[t]) == key)
            mem_read_std_string((const uint8_t*)tags[t] + kTag_Class, cls, sizeof(cls));
    send(kChoiceClassWear, 0, n, 0, key, cls);
    log_line("CLASSPICK", "-> cat %016llx wears %s", (unsigned long long)key,
             cls[0] ? cls : "no collar");
}

int tag_index(void* tag) {
    void* tags[kClassPickTags];
    const uint32_t n = read_tags(g.chooser, tags);
    for (uint32_t t = 0; t < n; ++t) if (tags[t] == tag) return (int)t;
    return -1;
}

// The host's own click on a collar. The friend's cats are the friend's to dress.
void* __fastcall tag_click(void* a, void* b, void* c, void* d) {
    if (!g.applying && client_chooser()) {
        // This player's click in its own chooser: its own cats only, and the host
        // is told, as from the mod's window.
        const uint64_t cur = current_cat(g.chooser);
        void* tag = nullptr;
        mem_read((const uint8_t*)a + 8, &tag, sizeof(tag));
        const uint64_t on = tag ? tag_cat(tag) : kFree;
        const int t = tag ? tag_index(tag) : -1;
        if (view_mine(cur) != 1 || (on != kFree && on != cur && view_mine(on) != 1) || t < 0) {
            if (g.said_cat != cur) {
                g.said_cat = cur;
                log_line("CLASSPICK", "that cat is the host's -- the host picks its collar");
            }
            return nullptr;
        }
        void* r = g.o_click(a, b, c, d);
        send_wear(cur);
        return r;
    }
    if (!g.applying && vote_on() && chooser_up()) {
        const uint64_t cur = current_cat(g.chooser);
        void* tag = nullptr;
        mem_read((const uint8_t*)a + 8, &tag, sizeof(tag));
        // A worn collar's click takes it off whoever wears it (sub_1401405A0's
        // second half), so the friend's collar is the friend's too.
        const uint64_t on = tag ? tag_cat(tag) : kFree;
        if (friends_cat(cur) || (on != kFree && friends_cat(on))) {
            if (g.said_cat != cur) {
                g.said_cat = cur;
                log_line("CLASSPICK", "that cat is the other player's -- they pick its collar");
            }
            return nullptr;
        }
    }
    return g.o_click(a, b, c, d);
}

constexpr uintptr_t kRva_EmbarkLambdaVt = 0xEE2250;
constexpr uintptr_t kRva_AcceptCollars = 0x13FCE0;
const uint8_t kAcceptCollarsHead[] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B};

void* __fastcall embark(void* a, void* b, void* c, void* d) {
    if (!shared_start()) return g.o_embark(a, b, c, d);
    void* screen = ((void**)a)[2];
    if (net_role() == NetRole::Host) {
        begin_ready(1, screen);
        if (ready.attempted_at && GetTickCount64() - ready.attempted_at >= kConfirmRetryMs)
            ready.attempted_at = 0;
    }
    press_ready(1, screen);
    return nullptr;
}

void commit_collars() {
    void* const* slot = (void* const*)addr_of_data(D_MewDirectorPtr);
    void* dir = nullptr;
    if (!slot || !mem_read(slot, &dir, sizeof(dir)) || !dir) return;
    g.embark_closure[0] = (void*)(g.base + kRva_EmbarkLambdaVt);
    g.embark_closure[1] = dir;
    g.embark_closure[2] = g.chooser;
    // From here the chooser hands its classes to the cats and frees its collars;
    // a list read now says no cat wears one, and the client took every host
    // cat's collar off by it (2026-11-05). So nothing more goes out of this one.
    g.embarking = g.chooser;
    g.embarking_at = GetTickCount64();
    // THE CLASS ABILITIES. The confirm gives each cat its class's abilities, and
    // draws them from the ability pool on the simulation stream (sub_1400B7320,
    // TLS+0x178) -- the friend's own stream drew others, and the two screens
    // showed the same cats with different abilities (2026-11-14). The host sends
    // the stream it confirms from; the friend's confirm starts from it.
    if (net_role() == NetRole::Host && net_active() && net_peer_count() >= 2) {
        if (const uint64_t* s = rng_global_stream()) {
            ChoiceMsg m{};
            m.kind      = kChoiceEmbarkRng;
            m.node_seed = s[0];
            m.cat       = s[1];
            snprintf(m.name, sizeof(m.name), "%016llx%016llx",
                     (unsigned long long)s[2], (unsigned long long)s[3]);
            net_send_choice(m);
        }
    }
    g.o_embark(g.embark_closure, nullptr, nullptr, nullptr);
}

uint64_t g_embark_rng[4] = {};
uint64_t g_embark_rng_at = 0;

bool patch(uintptr_t base, uintptr_t slot_rva, uintptr_t want, void* ours, fn_this& orig,
           const char* what) {
    void** slot = (void**)(base + slot_rva);
    void*  have = nullptr;
    DWORD  prot = 0;
    if (!mem_read(slot, &have, sizeof(have)) || (uintptr_t)have != base + want ||
        !VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &prot)) {
        log_line("CLASSPICK", "!! %s moved -- the other player cannot pick collars", what);
        return false;
    }
    orig  = (fn_this)have;
    *slot = ours;
    VirtualProtect(slot, sizeof(void*), prot, &prot);
    return true;
}

// EACH PLAYER DRESSES THEIR OWN CATS. The inventory screen asks
// sub_1400C4980(cat, slot) whether a slot is locked, for every slot as it draws
// (0x34D1C1...) and again before taking an item off (0x34FA93), and a locked
// slot takes nothing on and gives nothing up. Asked from that screen about the
// other player's cat, the answer here is "locked" -- so the game itself keeps
// the items where they are, nothing is half moved. The mod's own calls
// (classpick, the host putting on the friend's picks) come from elsewhere and
// get the game's answer.
constexpr uintptr_t kInvCodeFrom = 0x34B000;
constexpr uintptr_t kInvCodeTo   = 0x351000;
fn_locked o_locked_hook = nullptr;
uint64_t  said_locked   = 0;

int view_mine(uint64_t key);
bool host_gear_screen();

bool __fastcall slot_locked(void* cat, int slot) {
    const bool r = o_locked_hook(cat, slot);
    if (r || !cat || !net_active()) return r;
    const uintptr_t ret = (uintptr_t)_ReturnAddress() - g.base;
    if (ret < kInvCodeFrom || ret >= kInvCodeTo) return r;
    // Before the run the host dresses every cat: none of the host's slots is
    // locked. The client's are refused at the equip itself, not drawn crossed.
    if (net_role() != NetRole::Host && g.active && g.view.phase == 2) return r;
    if (host_gear_screen()) return r;
    if (run_gear()) return r;   // refused at the equip, as before the run
    uint64_t uid = 0;
    if (!mem_read(cat, &uid, sizeof(uid)) || !lockstep_cat_theirs(uid)) return r;
    if (said_locked != uid) {
        said_locked = uid;
        char name[48] = {};
        read_wstring((const uint8_t*)cat + kCat_Name, name, sizeof(name));
        log_line("CLASSPICK", "'%s' is the other player's cat -- its gear is theirs to change", name);
    }
    return true;
}

// CLIENT, its own gear screen before the run: what this player puts on or takes
// off goes to the host, as from the mod's window.
bool safe_kind(void* item, int* out);

// HOST, its gear screen before a run: each item put on or taken off, to the
// client, whose screen does the same with the same item.
bool host_gear_screen() {
    return net_role() == NetRole::Host && net_active() && net_peer_count() >= 2 && g.phase == 2;
}

// CLIENT, its gear screen before a run: only the host dresses the cats; a drop
// here is refused and the item goes back (the screen checks the answer).
bool client_watches(uintptr_t ret) {
    return ret >= kInvCodeFrom && ret < kInvCodeTo && net_role() != NetRole::Host &&
           net_active() && g.active && g.view.phase == 2;
}

// IN A RUN the backpack goes the way the gear screen before it does: each move
// as it is made, each player dressing their own cats, the host's game moving
// every item. The whole bag sent once the host's backpack closed made the
// friend wait for the host (2026-11-06).
bool in_a_run() { return leave_in_run() || savefile_adventure_is_loaded(); }

bool run_gear() {
    // Not lockstep_in_battle() alone: its battle stays "current" on the map
    // until the next one, so after the first fight the backpack went back to the
    // whole-bag sync, crosses and all (2026-11-07). A fight is not on the Map
    // scene.
    // Read a few times a second, not on each of the slot checks of a frame.
    static uint64_t at = 0;
    static bool     on_map = false;
    const uint64_t  now = GetTickCount64();
    if (now - at > 200) { at = now; on_map = leave_scene_up("Map"); }
    const bool fighting = combatlock_menu_live() || (lockstep_in_battle() && !on_map);
    return net_active() && net_peer_count() >= 2 && in_a_run() && !fighting &&
           (net_role() == NetRole::Host ? g.phase != 2 : !(g.active && g.view.phase == 2));
}

// 1 this player's cat in the run, 0 the other player's, -1 neither.
void assign_new_run_cats() {
    if (!net_active() || net_role() != NetRole::Host || net_peer_count() < 2 ||
        !in_a_run()) return;
    uint64_t ids[16]{};
    const uint32_t count = catsync_run_uids(ids, 16);
    bool known = false, unseen = false;
    for (uint32_t i = 0; i < count; ++i) {
        if (lockstep_cat_known(ids[i])) known = true;
        else unseen = true;
    }
    // The class chooser establishes the original party. Subsequent additions
    // use that same persistent ownership table as soon as they join the run.
    if (!unseen) return;
    if (!known) {
        uint64_t previous_ids[16]{};
        uint8_t previous_owners[16]{};
        if (!lockstep_owners_copy(previous_ids, previous_owners, 16)) return;
    }
    uint8_t owners[16]{};
    lockstep_claim_cats(ids, count, owners);
    for (uint32_t i = 0; i < count; ++i) {
        ChoiceMsg message{};
        message.kind = kChoiceRunOwner;
        message.cat = ids[i];
        message.aux = owners[i];
        net_send_choice(message);
    }
    log_line("CLASSPICK", "new party member assigned immediately; published %u cat owners", count);
}

int run_owner(void* cat) {
    assign_new_run_cats();
    uint64_t uid = 0;
    if (!cat || !mem_read(cat, &uid, sizeof(uid)) || !uid) return -1;
    if (lockstep_cat_theirs(uid)) return 0;
    // Until the host's ownership arrives, neither screen may dress a new cat.
    return lockstep_cat_known(uid) ? 1 : 0;
}

// CLIENT: a move onto or off its own cat, asked of the host.
void ask_equip(void* cat, void* item, int list) {
    int kind = -1;
    if (!cat || !item || !safe_kind(item, &kind)) return;
    ChoiceMsg m{};
    m.kind      = kChoiceClassEquip;
    m.cat       = key_of(cat);
    mem_read(item, &m.node_seed, sizeof(m.node_seed));
    m.aux       = (uint32_t)(kind & 0xFF) | ((uint32_t)(list & 0xFF) << 8);
    mem_read_std_string((const uint8_t*)item + kItem_Key, m.name, sizeof(m.name));
    net_send_choice(m);
    log_line("CLASSPICK", "-> asked the host to put '%s' on cat %016llx", m.name,
             (unsigned long long)m.cat);
}
void ask_unequip(void* cat, void* item, int list) {
    int kind = -1;
    if (!cat || !item || !safe_kind(item, &kind) || kind < 0 || kind >= (int)kClassPickSlots) return;
    ChoiceMsg m{};
    m.kind = kChoiceClassUnequip;
    m.cat  = key_of(cat);
    m.aux  = (uint32_t)kind | ((uint32_t)((list & 0xFF) + 1) << 8);   // +1: a list given
    net_send_choice(m);
    log_line("CLASSPICK", "-> asked the host to take slot %d off cat %016llx", kind,
             (unsigned long long)m.cat);
}

bool safe_kind(void* item, int* out);
int cat_index(uint64_t key);

uint64_t key_of(void* cat) {
    uint64_t key = 0;
    if (cat) mem_read((const uint8_t*)cat + kCat_Key, &key, sizeof(key));
    return key;
}

// The friend's cat, on the host's side.
bool friends_on_host(void* cat) {
    const int ci = cat_index(key_of(cat));
    return ci >= 0 && g.owner[ci];
}

// THE OTHER PLAYER'S CAT, DIMMED. The screen's update (slot 10, sub_14034D130)
// reads the cat it shows from +0x108 (a registry key) and shows or hides the
// "lock_<slot>" clips in two views, +0x40 and +0x48: UI objects whose +0x38 is
// their node map (sub_14005A100 by name, a const std::string&). Those clips sit
// in the slots' panel (the UI swf's sprite 3652: the frames and the locks), so
// that panel's node -- a lock's parent, node+0x38 -- is darkened through its
// colour transform: node+0x78, mul RGBA then add RGBA, floats (the node's
// constructor, sub_1409B08C0, sets 1,1,1,1, 0,0,0,0).
constexpr uintptr_t kRva_NodeByName = 0x5A100;
constexpr size_t    kInv_CatKey  = 0x108;
constexpr size_t    kInv_View[2] = { 0x40, 0x48 };
constexpr size_t    kView_Nodes  = 0x38;
constexpr size_t    kNode_Parent = 0x38;
constexpr size_t    kNode_Color  = 0x78;
constexpr float     kDim         = 0.4f;
using fn_node_by_name = void* (__fastcall*)(void*, const void*);
void* cat_by_key(uint64_t key);

struct MsString { char buf[16]; uint64_t size; uint64_t cap; };

void* safe_node(void* map, const MsString* s) {
    __try { return ((fn_node_by_name)(g.base + kRva_NodeByName))(map, s); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

// Whether the cat with this key is the other player's to dress, here and now.
bool theirs_to_dress(uint64_t key) {
    if (!key || !net_active()) return false;
    if (net_role() != NetRole::Host && g.active && g.view.phase == 2) return view_mine(key) == 0;
    void* cat = cat_by_key(key);
    if (!cat) return false;
    if (host_gear_screen()) return friends_on_host(cat);
    return run_gear() && run_owner(cat) == 0;
}

// The parent of the node named `child` in a UI object's node map (view+0x38),
// dimmed or back to full. True if it changed.
bool dim_parent_of(void* view, const char* child, bool dim) {
    const float want = dim ? kDim : 1.0f;
    MsString name{};
    strcpy_s(name.buf, child);
    name.size = strlen(name.buf);
    name.cap  = 15;
    void* map = nullptr;
    if (!view || !mem_read((const uint8_t*)view + kView_Nodes, &map, sizeof(map)) || !map)
        return false;
    void* node = safe_node(map, &name);
    void* panel = nullptr;
    if (!node || !mem_read((const uint8_t*)node + kNode_Parent, &panel, sizeof(panel)) || !panel)
        return false;
    float ct[8] = {};
    if (!mem_read((const uint8_t*)panel + kNode_Color, ct, sizeof(ct))) return false;
    // Only a transform this has set or the constructor's: one the game's own
    // tweens are running is left alone.
    const bool plain = (ct[0] == 1.0f || ct[0] == kDim) && ct[0] == ct[1] && ct[1] == ct[2] &&
                       ct[4] == 0.0f && ct[5] == 0.0f && ct[6] == 0.0f;
    if (!plain || ct[0] == want) return false;
    ct[0] = ct[1] = ct[2] = want;
    return mem_write((uint8_t*)panel + kNode_Color, ct, sizeof(float) * 3);
}

// THE CLASS CHOOSER, the same way: each collar's box (ClassTagBox, its update
// sub_1401402A0) keeps its picture in the UI object at +0x48, a "bg" node in
// its node map, whose parent is the box's. While the cat on screen
// (chooser+0xD0) is the other player's, every collar is dimmed: none is this
// player's to put on it.
constexpr size_t kTagBox_View = 0x48;

bool chooser_cat_theirs(uint64_t key) {
    if (!key || key == kFree || !net_active()) return false;
    if (net_role() != NetRole::Host) return g.active && view_mine(key) == 0;
    if (net_peer_count() < 2) return false;
    const int ci = cat_index(key);
    return ci >= 0 && g.owner[ci];
}

void dim_tag(void* tag) {
    static uint64_t said_key = 0;
    if (!tag || !g.base) return;
    void* ch = nullptr;
    void* view = nullptr;
    if (!mem_read((const uint8_t*)tag + kTag_Chooser, &ch, sizeof(ch)) || !ch ||
        !mem_read((const uint8_t*)tag + kTagBox_View, &view, sizeof(view)) || !view)
        return;
    const uint64_t key = current_cat(ch);
    const bool dim = chooser_cat_theirs(key);
    if (dim_parent_of(view, "bg", dim) && key != said_key) {
        said_key = key;
        log_line("CLASSPICK", "%s the collars for cat %016llx", dim ? "dimmed" : "undimmed",
                 (unsigned long long)key);
    }
}

void dim_slots(void* screen) {
    static uint64_t said_key = 0;
    static bool     said_dim = false;
    if (!screen || !g.base) return;
    uint64_t key = 0;
    if (!mem_read((const uint8_t*)screen + kInv_CatKey, &key, sizeof(key))) return;
    const bool dim = theirs_to_dress(key);
    bool changed = false;
    for (size_t v : kInv_View) {
        void* view = nullptr;
        if (mem_read((const uint8_t*)screen + v, &view, sizeof(view)) && view &&
            dim_parent_of(view, "lock_weapon", dim))
            changed = true;
    }
    if (changed && (key != said_key || dim != said_dim)) {
        said_key = key;
        said_dim = dim;
        log_line("CLASSPICK", "%s cat %016llx's slots", dim ? "dimmed the other player's" : "undimmed",
                 (unsigned long long)key);
    }
}

bool __fastcall equip_hook(void* cat, void* item, int list, int flag) {
    const uintptr_t ret = (uintptr_t)_ReturnAddress() - g.base;
    // Each player dresses their own cats; the host's game alone moves an item,
    // so one is never in two places. The client's drop on its own cat is asked
    // of the host and shows when the host's answer comes back as a move.
    if (client_watches(ret)) {
        if (cat && item && view_mine(key_of(cat)) == 1) ask_equip(cat, item, list);
        return false;
    }
    const bool in_inv = ret >= kInvCodeFrom && ret < kInvCodeTo;
    const int  owner  = in_inv && run_gear() ? run_owner(cat) : -1;
    if (owner >= 0 && net_role() != NetRole::Host) {
        if (owner == 1) ask_equip(cat, item, list);
        return false;
    }
    if (owner == 0) return false;   // the host's backpack, the friend's cat
    if (in_inv && host_gear_screen() && friends_on_host(cat))
        return false;   // the friend's cat: theirs to dress
    const bool watch = cat && item && in_inv && (host_gear_screen() || owner == 1);
    uint64_t id = 0;
    char key[48] = {};
    if (watch) {
        mem_read(item, &id, sizeof(id));
        mem_read_std_string((const uint8_t*)item + kItem_Key, key, sizeof(key));
    }
    const bool ok = g.o_equip_hook(cat, item, list, flag);
    // The item's fields are read before: the equip moves it out of its list node.
    if (ok && watch) {
        ChoiceMsg m{};
        m.kind = kChoiceGearOn;
        mem_read((const uint8_t*)cat + kCat_Key, &m.cat, sizeof(m.cat));
        m.node_seed = id;
        strncpy_s(m.name, key, _TRUNCATE);
        m.aux = (uint32_t)(list & 0xFF);
        net_send_choice(m);
        log_line("CLASSPICK", "-> put '%s' on cat %016llx, for the other player's screen", key,
                 (unsigned long long)m.cat);
    }
    return ok;
}

bool __fastcall unequip_hook(void* cat, void* item, int list, int flag) {
    const uintptr_t ret = (uintptr_t)_ReturnAddress() - g.base;
    if (client_watches(ret)) {
        if (cat && item && view_mine(key_of(cat)) == 1) ask_unequip(cat, item, list);
        return false;
    }
    const bool in_inv = ret >= kInvCodeFrom && ret < kInvCodeTo;
    const int  owner  = in_inv && run_gear() ? run_owner(cat) : -1;
    if (owner >= 0 && net_role() != NetRole::Host) {
        if (owner == 1) ask_unequip(cat, item, list);
        return false;
    }
    if (owner == 0) return false;
    if (in_inv && host_gear_screen() && friends_on_host(cat))
        return false;
    const bool watch = cat && item && in_inv && (host_gear_screen() || owner == 1);
    uint64_t id = 0;
    char key[48] = {};
    if (watch) {
        mem_read(item, &id, sizeof(id));
        mem_read_std_string((const uint8_t*)item + kItem_Key, key, sizeof(key));
    }
    const bool ok = g.o_unequip_hook(cat, item, list, flag);
    if (ok && watch) {
        ChoiceMsg m{};
        m.kind = kChoiceGearOff;
        mem_read((const uint8_t*)cat + kCat_Key, &m.cat, sizeof(m.cat));
        m.node_seed = id;
        strncpy_s(m.name, key, _TRUNCATE);
        m.aux = (uint32_t)(list & 0xFF);
        net_send_choice(m);
        log_line("CLASSPICK", "-> took '%s' off cat %016llx, for the other player's screen", key,
                 (unsigned long long)m.cat);
    }
    return ok;
}

void hook_gear(uintptr_t base) {
    void* e = (void*)(base + kRva_Equip);
    void* u = (void*)(base + kRva_Unequip);
    if (MH_CreateHook(e, (void*)&equip_hook, (void**)&g.o_equip_hook) != MH_OK ||
        MH_EnableHook(e) != MH_OK)
        log_line("CLASSPICK", "!! could not watch the gear screen's equip -- the client's own picks stay home");
    if (MH_CreateHook(u, (void*)&unequip_hook, (void**)&g.o_unequip_hook) != MH_OK ||
        MH_EnableHook(u) != MH_OK)
        log_line("CLASSPICK", "!! could not watch the gear screen's unequip");
}

void hook_slot_locked(uintptr_t base) {
    void* at = (void*)(base + kRva_SlotLocked);
    if (MH_CreateHook(at, (void*)&slot_locked, (void**)&o_locked_hook) != MH_OK ||
        MH_EnableHook(at) != MH_OK) {
        o_locked_hook = nullptr;
        log_line("CLASSPICK", "!! could not hook the slot lock -- either player can dress any cat");
    }
}

// --- the host ----------------------------------------------------------------

// The cats each player put in the House's box are that player's: pinned before
// the split, which keeps a cat's row and deals only cats nobody picked.
void pin_friend_picks(const uint64_t* uid, uint32_t n) {
    const uint32_t players = net_peer_count();
    if (players < 2) return;
    uint32_t counts[kMaxPeers] = {};
    uint32_t capacity[kMaxPeers] = {};
    int owners[kClassPickCats];
    for (uint32_t p = 0; p < players; ++p)
        capacity[p] = n / players + (p < n % players ? 1 : 0);
    // Preserve each player's picks up to their share, then distribute the
    // remaining cats to players whose share is still incomplete.
    for (uint32_t i = 0; i < n; ++i) {
        const int p = startrun_box_picker(g.key[i]);
        owners[i] = -1;
        if (p >= 0 && (uint32_t)p < players && counts[p] < capacity[p]) {
            owners[i] = p;
            ++counts[p];
        }
    }
    for (uint32_t i = 0; i < n; ++i) {
        if (owners[i] < 0) {
            for (uint32_t p = 0; p < players; ++p) {
                if (counts[p] >= capacity[p]) continue;
                owners[i] = (int)p;
                ++counts[p];
                break;
            }
        }
        lockstep_owner_put(uid[i], (uint8_t)owners[i]);
        log_line("CLASSPICK", "  cat '%s' assigned to player %d", g.name[i], owners[i]);
    }
}

void claim(void* ch) {
    uint8_t* begin = nullptr;
    uint8_t* end   = nullptr;
    if (!mem_read((const uint8_t*)ch + kCh_CopyBegin, &begin, sizeof(begin)) ||
        !mem_read((const uint8_t*)ch + kCh_CopyEnd, &end, sizeof(end)) || !begin || end < begin)
        return;
    uint32_t n = (uint32_t)((end - begin) / kCat_Size);
    if (n > kClassPickCats) n = kClassPickCats;
    uint64_t uid[kClassPickCats] = {};
    for (uint32_t i = 0; i < n; ++i) {
        const uint8_t* cat = begin + i * kCat_Size;
        if (!mem_read(cat + kCat_Key, &g.key[i], sizeof(g.key[i])) ||
            !mem_read(cat + kCat_Uid, &uid[i], sizeof(uid[i])))
            return;
        read_wstring(cat + kCat_Name, g.name[i], sizeof(g.name[i]));
    }
    g.cats = n;
    for (uint32_t i = 0; i < n; ++i) g.uid[i] = uid[i];
    pin_friend_picks(uid, n);
    lockstep_claim_cats(uid, n, g.owner);
    g.claimed_for = ch;
    for (uint32_t i = 0; i < n; ++i)
        log_line("CLASSPICK", "  cat '%s' (%016llx) -> player %u", g.name[i],
                 (unsigned long long)uid[i], (unsigned)g.owner[i]);
}

// GEAR WITH NO COLLARS FIRST. Cats that have a class already -- the retired
// ones sent to hold the House against the Guillotine, 2026-11-05 -- go straight
// to the inventory screen, and the friend saw nothing: its cats came from the
// chooser. Here they come from the run's own list, the one that screen shows.
bool claim_run() {
    uint64_t uid[kClassPickCats] = {};
    const uint32_t n = catsync_run_uids(uid, kClassPickCats);
    if (!n) return false;
    for (uint32_t i = 0; i < n; ++i) {
        void* cat = catsync_cat_by_uid(uid[i]);
        if (!cat || !mem_read((const uint8_t*)cat + kCat_Key, &g.key[i], sizeof(g.key[i])))
            return false;
        read_wstring((const uint8_t*)cat + kCat_Name, g.name[i], sizeof(g.name[i]));
    }
    g.cats = n;
    for (uint32_t i = 0; i < n; ++i) g.uid[i] = uid[i];
    pin_friend_picks(uid, n);
    lockstep_claim_cats(uid, n, g.owner);
    g.claimed_for = nullptr;
    log_line("CLASSPICK", "the gear screen came up with no collars before it -- %u cat(s) from"
                          " the run", n);
    for (uint32_t i = 0; i < n; ++i)
        log_line("CLASSPICK", "  cat '%s' (%016llx) -> player %u", g.name[i],
                 (unsigned long long)uid[i], (unsigned)g.owner[i]);
    return true;
}

// THE CAROUSEL. The chooser shows its cats one at a time through the object at
// +0x48: items at +0x38..+0x40, the shown one at +0x78 (an int taken modulo the
// count, read so at 0x140140762). The collar click animates the collar onto the
// item shown there, and the cat on screen follows it -- so a collar put on
// another player's cat turned this player's screen to that cat (2026-11-13).
// For the length of the click it shows the cat being dressed, then the one it
// showed before, as the gear screen leaves this player's cat alone.
constexpr uintptr_t kCh_Carousel  = 0x48;
constexpr uintptr_t kCar_Begin    = 0x38;
constexpr uintptr_t kCar_End      = 0x40;
constexpr uintptr_t kCar_Shown    = 0x78;
constexpr uintptr_t kCopy_Stride  = 0xC58;
constexpr uintptr_t kCopy_Key     = 0xC48;

// THE NAME. The click ends in the carousel's refresh (sub_1400DF2E0, from
// 0x140140B49 after the class goes in), and that refresh ends by selecting the
// cat it shows: CatSelector::select (sub_1400E18B0, carousel, key) writes the key
// at +0x88 and fills the card at +0x70 -- the cat's name, level, class. Shown
// the dressed cat for the click, the card kept its name after the carousel was
// put back, and the other player's screen named the wrong cat (2026-11-14). The
// cat it showed before is selected again afterwards.
constexpr uintptr_t kRva_CarSelect = 0xE18B0;
constexpr uintptr_t kCar_Key       = 0x88;
const uint8_t kCarSelectHead[8]    = { 0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C };
using fn_car_select = void (__fastcall*)(void*, uint64_t);

bool safe_car_select(void* car, uint64_t key) {
    static fn_car_select f = nullptr;
    static bool checked = false;
    if (!checked) {
        checked = true;
        const uintptr_t at = (uintptr_t)GetModuleHandleW(nullptr) + kRva_CarSelect;
        if (!memcmp((const void*)at, kCarSelectHead, sizeof(kCarSelectHead))) f = (fn_car_select)at;
        else log_line("CLASSPICK", "!! the carousel's select moved -- the name may follow the other player's collar");
    }
    if (!f) return false;
    __try { f(car, key); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void click_as(void* tag, uint64_t key) {
    const uint64_t cur = current_cat(g.chooser);
    // Where the carousel is, and where the cat being dressed is in it.
    uint8_t* car = nullptr;
    int32_t  shown = 0, want = -1;
    uint64_t named = 0;   // the cat the card names
    if (mem_read((const uint8_t*)g.chooser + kCh_Carousel, &car, sizeof(car)) && car &&
        mem_read(car + kCar_Shown, &shown, sizeof(shown)) &&
        mem_read(car + kCar_Key, &named, sizeof(named))) {
        uintptr_t cb = 0, ce = 0, ib = 0, ie = 0;
        if (mem_read((const uint8_t*)g.chooser + kCh_CopyBegin, &cb, sizeof(cb)) &&
            mem_read((const uint8_t*)g.chooser + kCh_CopyEnd, &ce, sizeof(ce)) &&
            mem_read(car + kCar_Begin, &ib, sizeof(ib)) && mem_read(car + kCar_End, &ie, sizeof(ie)) &&
            cb && ce > cb && ib && ie > ib) {
            const int32_t n = (int32_t)((ce - cb) / kCopy_Stride);
            if (n > 0 && n == (int32_t)((ie - ib) / 8)) {
                for (int32_t i = 0; i < n; ++i) {
                    uint64_t k = 0;
                    if (mem_read((const void*)(cb + (uintptr_t)i * kCopy_Stride + kCopy_Key), &k, sizeof(k)) &&
                        k == key) { want = i; break; }
                }
                if (want >= 0) {
                    const int32_t at = ((shown % n) + n) % n;
                    const int32_t to = shown + (want - at);
                    mem_write(car + kCar_Shown, &to, sizeof(to));
                }
            }
        }
    } else {
        car = nullptr;
    }
    mem_write((uint8_t*)g.chooser + kCh_Current, &key, sizeof(key));
    g.applying = true;
    g.click(tag);
    g.applying = false;
    mem_write((uint8_t*)g.chooser + kCh_Current, &cur, sizeof(cur));
    if (car) {
        mem_write(car + kCar_Shown, &shown, sizeof(shown));
        uint64_t now_named = 0;
        if (want >= 0 && mem_read(car + kCar_Key, &now_named, sizeof(now_named)) &&
            now_named != named && named && named != ~0ull &&
            !safe_car_select(car, named))
            log_line("CLASSPICK", "!! putting the name back on the carousel faulted");
    }
    g.sent_hash = 0;
}

// The friend's cat `p.key` wears collar p.tag, or none (kNoCollar). Clicking the
// wanted collar swaps the old one off; none takes the worn one off.
void apply_wear(const Pick& p) {
    void* tags[kClassPickTags];
    const uint32_t n = read_tags(g.chooser, tags);
    const int ci = cat_index(p.key);
    if (ci < 0 || !g.owner[ci]) {
        log_line("CLASSPICK", "!! refused a collar for cat %016llx -- not the other player's",
                 (unsigned long long)p.key);
        return;
    }
    int worn = -1;
    for (uint32_t t = 0; t < n; ++t) if (tag_cat(tags[t]) == p.key) worn = (int)t;
    if (!p.name[0]) {
        if (worn < 0) return;
        click_as(tags[worn], p.key);
        log_line("CLASSPICK", "<- '%s' wears no collar now", g.name[ci]);
        return;
    }
    // By class: the chooser keeps its collars in an order of its own (a worn one
    // leaves the grid), so an index means one thing here and another there.
    if (worn >= 0) {
        char cls[48] = {};
        mem_read_std_string((const uint8_t*)tags[worn] + kTag_Class, cls, sizeof(cls));
        if (strcmp(cls, p.name) == 0) return;
    }
    int want = -1;
    for (uint32_t t = 0; t < n && want < 0; ++t) {
        char cls[48] = {};
        mem_read_std_string((const uint8_t*)tags[t] + kTag_Class, cls, sizeof(cls));
        if (strcmp(cls, p.name) == 0 && tag_cat(tags[t]) == kFree) want = (int)t;
    }
    if (want < 0) {
        log_line("CLASSPICK", "no free '%s' collar here -- '%s' keeps its own", p.name, g.name[ci]);
        return;
    }
    click_as(tags[want], p.key);
    log_line("CLASSPICK", "<- '%s' wears the '%s' collar now", g.name[ci], p.name);
}

void apply(const Pick& p) {
    if (p.state) { apply_wear(p); return; }
    void* tags[kClassPickTags];
    const uint32_t n = read_tags(g.chooser, tags);
    const int ci = cat_index(p.key);
    char have[48] = {};
    if (p.tag < n) mem_read_std_string((const uint8_t*)tags[p.tag] + kTag_Class, have, sizeof(have));
    if (ci < 0 || !g.owner[ci] || p.tag >= n || strcmp(have, p.name) != 0) {
        log_line("CLASSPICK", "!! refused the other player's collar '%s' for cat %016llx --"
                              " not their cat, or the collars moved", p.name,
                 (unsigned long long)p.key);
        return;
    }
    const uint64_t on = tag_cat(tags[p.tag]);
    // Worn by this cat: the same click takes it off.
    if (on != kFree && on != p.key) {
        log_line("CLASSPICK", "the '%s' collar is already on another cat", p.name);
        return;
    }
    // The click dresses the cat on screen; for the length of it, that is the
    // friend's cat.
    click_as(tags[p.tag], p.key);
    log_line("CLASSPICK", on == p.key ? "<- the other player took the '%s' collar off '%s'"
                                      : "<- the other player put the '%s' collar on '%s'",
             p.name, g.name[ci]);
    g.sent_hash = 0;
}

struct PartVec { uint32_t cap; uint32_t count; uint64_t* data; };

bool safe_parts(void* genome, PartVec* out) {
    __try { g.parts(genome, out); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Cat `c`'s mutations into g.muts[c], once per cat: the list the game hands back
// is its own allocation and is left to it (a few bytes, once a cat).
void read_mutations(uint32_t c, void* cat) {
    if (g.mut_key[c] == g.key[c]) return;
    g.muts[c][0] = 0;
    void* genome = cat;
    PartVec v{};
    const char* why = !g.parts ? "no part list call"
                    : !cat ? "no cat"
                    : !safe_parts(genome, &v) ? "the part list faulted"
                    : v.count > 32 ? "too many parts" : nullptr;
    if (why) {
        // Once a cat; it is looked at again next time all the same.
        static uint64_t said[kClassPickCats] = {};
        if (said[c] != g.key[c]) {
            said[c] = g.key[c];
            log_line("CLASSPICK", "!! cat '%s': no mutations read -- %s (genome %p)", g.name[c], why,
                     genome);
        }
        return;
    }
    g.mut_key[c] = g.key[c];
    if (!v.count || !v.data) {
        log_line("CLASSPICK", "  cat '%s' has no mutations", g.name[c]);
        return;
    }
    char out[48] = {};
    char all[192] = {};
    size_t n = 0, na = 0;
    for (uint32_t i = 0; i < v.count; ++i) {
        uint64_t p = 0;
        if (!mem_read(&v.data[i], &p, sizeof(p))) break;
        const uint32_t slot = (uint32_t)p, id = (uint32_t)(p >> 32);
        na += _snprintf_s(all + na, sizeof(all) - na, _TRUNCATE, "%s%u:%u", na ? "," : "", slot, id);
        if (id < kFirstMutation) continue;
        char one[16];
        const int w = _snprintf_s(one, sizeof(one), _TRUNCATE, "%s%u:%u", n ? "," : "", slot, id);
        if (w <= 0 || n + (size_t)w >= sizeof(out)) break;
        memcpy(out + n, one, (size_t)w + 1);
        n += (size_t)w;
    }
    strncpy_s(g.muts[c], out, _TRUNCATE);
    log_line("CLASSPICK", "  cat '%s' parts %s -- mutations: %s", g.name[c], all,
             out[0] ? out : "none");
}

bool safe_kind(void* item, int* out) {
    __try { *out = g.kind(item); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool safe_locked(void* cat, int kind, bool* out) {
    __try { *out = g.locked(cat, kind); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool safe_equip(void* cat, void* item, int list, bool* out) {
    __try { *out = g.equip(cat, item, list, 0); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void* inventory() {
    void* inv = nullptr;
    if (!g.base || !mem_read((const void*)(g.base + kRva_Inventory), &inv, sizeof(inv)))
        return nullptr;
    return inv;
}

// Walks one of the Inventory's lists. `fn` gets the Item and returns false to stop.
template <class F> void each_item(void* inv, uint8_t list, F fn) {
    uint8_t* head = nullptr;
    if (!mem_read((const uint8_t*)inv + kInv_List[list], &head, sizeof(head)) || !head) return;
    uint8_t* node = nullptr;
    if (!mem_read(head, &node, sizeof(node))) return;
    for (uint32_t guard = 0; node && node != head && guard < 4096; ++guard) {
        if (!fn(node + kNode_Item)) return;
        if (!mem_read(node, &node, sizeof(node))) return;
    }
}

// An item of the inventory: the one with this id, else one of the same key.
// Ids are handed out as a save loads and the two games' differ (2026-11-05: the
// friend's "Gobbler" was not the host's); two items of one key are alike.
uint8_t* find_item(uint64_t id, const char* key) {
    void* inv = inventory();
    if (!inv) return nullptr;
    uint8_t* by_key = nullptr;
    uint8_t* by_id  = nullptr;
    for (uint8_t list = 0; list < 2 && !by_id; ++list)
        each_item(inv, list, [&](uint8_t* item) {
            uint64_t have = 0;
            char k[48] = {};
            mem_read(item, &have, sizeof(have));
            mem_read_std_string(item + kItem_Key, k, sizeof(k));
            if (strcmp(k, key) != 0) return true;
            if (have == id) { by_id = item; return false; }
            if (!by_key) by_key = item;
            return true;
        });
    return by_id ? by_id : by_key;
}

struct Items {
    uint32_t n = 0;
    uint64_t id[kClassPickItems]       = {};
    char     name[kClassPickItems][48] = {};
    uint8_t  kind[kClassPickItems]     = {};
    uint8_t  list[kClassPickItems]     = {};
};

void read_items(Items& out) {
    void* inv = inventory();
    if (!inv) return;
    for (uint8_t list = 0; list < 2; ++list)
        each_item(inv, list, [&](uint8_t* item) {
            if (out.n >= kClassPickItems) return false;
            int kind = -1;
            if (!safe_kind(item, &kind) || kind < 0 || kind >= (int)kClassPickSlots) return true;
            const uint32_t i = out.n;
            if (!mem_read(item, &out.id[i], sizeof(out.id[i]))) return true;
            mem_read_std_string(item + kItem_Key, out.name[i], sizeof(out.name[i]));
            out.kind[i] = (uint8_t)kind;
            out.list[i] = list;
            ++out.n;
            return true;
        });
}

void slot_name(uint32_t cat, uint32_t kind, char* out, size_t cap) {
    out[0] = 0;
    void* data = run_cat(cat);
    if (!data) return;
    const uint8_t* slot = (const uint8_t*)data + kCat_Slots + kind * kSlot_Stride;
    uint64_t id = 0;
    if (!mem_read(slot, &id, sizeof(id)) || id == kFree) return;
    mem_read_std_string(slot + kItem_Key, out, cap);
}

void* cat_by_key(uint64_t key);

// HOST: the friend's cat a move of theirs names, and its name for the log.
void* friends_cat(uint64_t key, char* nm, size_t cap) {
    nm[0] = 0;
    void* cat = nullptr;
    if (g.phase != 2 && run_gear()) {
        cat = cat_by_key(key);
        if (cat && run_owner(cat) != 0) cat = nullptr;
        if (cat) read_wstring((const uint8_t*)cat + kCat_Name, nm, cap);
        return cat;
    }
    const int ci = cat_index(key);
    cat = ci >= 0 && g.owner[ci] ? run_cat((uint32_t)ci) : nullptr;
    if (cat) strncpy_s(nm, cap, g.name[ci], _TRUNCATE);
    return cat;
}

void apply_equip(const Equip& e) {
    char nm[48];
    void* cat = friends_cat(e.key, nm, sizeof(nm));
    if (!cat || e.list > 1 || e.kind >= kClassPickSlots) {
        log_line("CLASSPICK", "!! refused the other player's '%s' -- not their cat", e.name);
        return;
    }
    // In either list (the gear screen's own equip names the list the slot's old
    // item goes back to, not the one this came from), by id or by key.
    void* found = find_item(e.item, e.name);
    if (!found) {
        log_line("CLASSPICK", "the '%s' the other player wanted is gone -- someone took it", e.name);
        return;
    }
    int kind = -1;
    bool locked = true, ok = false;
    if (!safe_kind(found, &kind) || kind != e.kind ||
        !safe_locked(cat, kind, &locked) || locked) {
        log_line("CLASSPICK", "'%s' cannot go on '%s' -- the slot is locked or the item moved",
                 e.name, nm);
        return;
    }
    if (!safe_equip(cat, found, e.list, &ok) || !ok) {
        log_line("CLASSPICK", "!! the game would not put '%s' on '%s'", e.name, nm);
        return;
    }
    {
        ChoiceMsg m{};
        m.kind      = kChoiceGearOn;
        m.cat       = e.key;
        m.node_seed = e.item;
        m.aux       = e.list;
        strncpy_s(m.name, e.name, _TRUNCATE);
        net_send_choice(m);
    }
    char real[48] = {};
    read_wstring((const uint8_t*)cat + kCat_Name, real, sizeof(real));
    log_line("CLASSPICK", "<- the other player put '%s' on '%s' (slot %u; the game's cat '%s')",
             e.name, nm, (unsigned)kind, real);
    g.sent_hash = 0;
}

bool safe_unequip(void* cat, void* item, int list, bool* out) {
    __try { *out = g.unequip(cat, item, list, 0); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void apply_unequip(const Equip& e) {
    char nm[48];
    void* cat = friends_cat(e.key, nm, sizeof(nm));
    if (!cat || e.kind >= kClassPickSlots || !g.unequip) {
        log_line("CLASSPICK", "!! refused taking an item off -- not the other player's cat");
        return;
    }
    uint8_t* slot = (uint8_t*)cat + kCat_Slots + e.kind * kSlot_Stride;
    uint64_t id = kFree;
    char key[48] = {};
    if (!mem_read(slot, &id, sizeof(id)) || id == kFree) return;   // nothing on
    mem_read_std_string(slot + kItem_Key, key, sizeof(key));
    bool locked = true, ok = false;
    if (!safe_locked(cat, e.kind, &locked) || locked) {
        log_line("CLASSPICK", "'%s' cannot come off '%s' -- the slot is locked", key, nm);
        return;
    }
    if (!safe_unequip(cat, slot, e.list, &ok) || !ok) {
        log_line("CLASSPICK", "!! the game would not take '%s' off '%s'", key, nm);
        return;
    }
    {
        ChoiceMsg m{};
        m.kind      = kChoiceGearOff;
        m.cat       = e.key;
        m.node_seed = id;
        m.aux       = e.list;
        strncpy_s(m.name, key, _TRUNCATE);
        net_send_choice(m);
    }
    log_line("CLASSPICK", "<- the other player took '%s' off '%s', into the storage", key,
             nm);
    g.sent_hash = 0;
}

void send(uint8_t kind, uint32_t index, uint32_t count, uint32_t aux, uint64_t cat,
          const char* name) {
    ChoiceMsg m{};
    m.kind  = kind;
    m.index = index;
    m.count = count;
    m.aux   = aux;
    m.cat   = cat;
    if (name) strncpy_s(m.name, name, _TRUNCATE);
    net_send_choice(m);
}

void publish(uint8_t phase) {
    void* tags[kClassPickTags];
    const uint32_t n = phase == 1 ? read_tags(g.chooser, tags) : 0;
    uint64_t holder[kClassPickTags] = {};
    char     cls[kClassPickTags][48] = {};
    uint64_t h = 0xCBF29CE484222325ull ^ g.cats ^ ((uint64_t)n << 32);
    for (uint32_t t = 0; t < n; ++t) {
        const uint64_t on = tag_cat(tags[t]);
        holder[t] = on == kFree ? 0 : on;
        mem_read_std_string((const uint8_t*)tags[t] + kTag_Class, cls[t], sizeof(cls[t]));
        h = (h ^ holder[t]) * 0x100000001B3ull;
        for (const char* s = cls[t]; *s; ++s) h = (h ^ (uint8_t)*s) * 0x100000001B3ull;
    }
    static Items items;
    static char  slots[kClassPickCats][kClassPickSlots][48];
    items = Items{};
    if (phase == 2) read_items(items);
    for (uint32_t i = 0; i < items.n; ++i) {
        h = (h ^ items.id[i] ^ ((uint64_t)items.list[i] << 56)) * 0x100000001B3ull;
    }
    static int32_t stats[kClassPickCats][kClassPickStats];
    static int32_t bonuses[kClassPickCats][kClassPickStats];
    static bool    have[kClassPickCats];
    for (uint32_t c = 0; c < g.cats; ++c) {
        void* data = run_cat(c);
        int32_t bonus[kClassPickStats] = {};
        have[c] = data && mem_read((const uint8_t*)data + kCat_Stats, stats[c], sizeof(stats[c])) &&
                  mem_read((const uint8_t*)data + kCat_StatsBonus, bonus, sizeof(bonus));
        read_mutations(c, data);
        for (const char* s = g.muts[c]; *s; ++s) h = (h ^ (uint8_t)*s) * 0x100000001B3ull;
        if (have[c])
            for (uint32_t s = 0; s < kClassPickStats; ++s) stats[c][s] += bonus[s];
        for (uint32_t s = 0; s < kClassPickStats; ++s) bonuses[c][s] = have[c] ? bonus[s] : 0;
        if (have[c])
            for (uint32_t s = 0; s < kClassPickStats; ++s)
                h = (h ^ (uint32_t)stats[c][s]) * 0x100000001B3ull;
    }
    for (uint32_t c = 0; c < g.cats; ++c)
        for (uint32_t k = 0; k < kClassPickSlots; ++k) {
            slots[c][k][0] = 0;
            if (phase == 2) slot_name(c, k, slots[c][k], sizeof(slots[c][k]));
            for (const char* s = slots[c][k]; *s; ++s) h = (h ^ (uint8_t)*s) * 0x100000001B3ull;
            h = (h ^ (c * 8 + k)) * 0x100000001B3ull;
        }

    h = (h ^ phase) * 0x100000001B3ull;
    const uint64_t now = GetTickCount64();
    if (h == g.sent_hash && now - g.sent_at < kResendMs) return;
    if (phase == 2 && g.claimed_for && g.phase != phase) {
        // Send the resolved abilities and passives separately from ordinary
        // CATDATA, which intentionally waits until the map opens.
        ChoiceMsg batch{};
        batch.kind = kChoiceGearCatBatch;
        batch.count = g.cats;
        if (!net_send_choice(batch)) return;
        for (uint32_t i = 0; i < g.cats; ++i) {
            CatDataMsg cat{};
            if (!catsync_snapshot(run_cat(i), cat)) return;
            const bool sent = net_send_gearcat(cat);
            free(cat.data);
            if (!sent) return;
        }
        log_line("CLASSPICK", "-> sent %u party snapshots with resolved starter abilities", g.cats);
    } else if (phase == 2 && g.phase != phase) {
        catsync_push_keys(g.key, g.cats, "the party on the gear screen");
    }
    if (phase == 1 || g.claimed_for || (g.inv_screen && g.inv_screen == g.adventure_gear)) {
        begin_ready(phase, phase == 1 ? g.chooser : g.inv_screen);
        publish_ready();
    }
    for (uint32_t i = 0; i < g.cats; ++i)
        send(kChoiceClassCat, i, g.cats, g.owner[i], g.key[i], g.name[i]);
    for (uint32_t t = 0; t < n; ++t)
        send(kChoiceClassTag, t, n, 0, holder[t], cls[t]);
    for (uint32_t i = 0; i < items.n; ++i)
        send(kChoiceClassItem, i, items.n, items.kind[i] | (items.list[i] << 8), items.id[i],
             items.name[i]);
    for (uint32_t c = 0; c < g.cats; ++c)
        for (uint32_t k = 0; k < kClassPickSlots; ++k)
            send(kChoiceClassSlot, c, k, 0, g.key[c], slots[c][k]);
    for (uint32_t c = 0; c < g.cats; ++c) {
        if (!have[c]) continue;
        auto u16 = [&](uint32_t s) { return (uint64_t)(uint16_t)(int16_t)stats[c][s]; };
        ChoiceMsg m{};
        m.kind      = kChoiceClassStats;
        m.index     = c;
        m.cat       = g.key[c];
        m.node_seed = u16(0) | (u16(1) << 16) | (u16(2) << 32) | (u16(3) << 48);
        m.aux       = (uint32_t)(u16(4) | (u16(5) << 16));
        m.count     = (uint32_t)u16(6);
        net_send_choice(m);
        auto b16 = [&](uint32_t s) { return (uint64_t)(uint16_t)(int16_t)bonuses[c][s]; };
        ChoiceMsg bm = m;
        bm.kind      = kChoiceClassBonus;
        bm.node_seed = b16(0) | (b16(1) << 16) | (b16(2) << 32) | (b16(3) << 48);
        bm.aux       = (uint32_t)(b16(4) | (b16(5) << 16));
        bm.count     = (uint32_t)b16(6);
        net_send_choice(bm);
    }
    for (uint32_t c = 0; c < g.cats; ++c)
        if (g.muts[c][0]) send(kChoiceClassMuts, c, 0, 0, g.key[c], g.muts[c]);
    send(kChoiceClassEnd, n, g.cats, phase, 0, nullptr);
    if (!g.open_sent || g.phase != phase) {
        if (phase == 1)
            log_line("CLASSPICK", "the class chooser is up -- %u cat(s), %u collar(s), sent to"
                                  " the other player", g.cats, n);
        else
            log_line("CLASSPICK", "the gear screen is up -- %u cat(s), %u item(s), sent to"
                                  " the other player", g.cats, items.n);
    }
    g.open_sent = true;
    g.phase     = phase;
    g.sent_hash = h;
    g.sent_at   = now;
}

// CLIENT: a cat by its registry key.
void* cat_by_key(uint64_t key) {
    if (!g.lookup || !key) return nullptr;
    void* const* slot = (void* const*)addr_of_data(D_MewDirectorPtr);
    void* dir = nullptr;
    void* reg = nullptr;
    void* cat = nullptr;
    if (!slot || !mem_read(slot, &dir, sizeof(dir)) || !dir ||
        !mem_read((const uint8_t*)dir + kDir_Registry, &reg, sizeof(reg)) || !reg ||
        !safe_lookup(reg, key, &cat))
        return nullptr;
    return cat;
}

void refresh_inventory_badge(void* screen) {
    g.inv_badge_at = 0;
    g.inv_badge = ClassCatBadgeView{};
    if (!net_active() || !screen) return;
    uint64_t key = 0;
    if (!mem_read((uint8_t*)screen + kInv_CatKey, &key, sizeof(key)) || !key || key == kFree)
        return;
    // Resolve only from the native inventory update, never from the renderer.
    void* cat = cat_by_key(key);
    uint64_t uid = 0, actual_key = 0;
    if (!cat || !mem_read((uint8_t*)cat + kCat_Key, &actual_key, sizeof(actual_key)) ||
        actual_key != key || !mem_read(cat, &uid, sizeof(uid)) || !uid) return;
    uint8_t owner = 0xFF;
    // During the initial gear stage use the same table as the collar chooser.
    if (host_gear_screen()) {
        const int ci = cat_index(key);
        if (ci >= 0) owner = g.owner[ci];
    } else if (net_role() != NetRole::Host && g.active && g.view.phase == 2) {
        for (uint32_t i = 0; i < g.view.cats; ++i)
            if (g.view.cat_key[i] == key) { owner = g.view.cat_owner[i]; break; }
    }
    if (owner >= kMaxPeers) {
        uint64_t ids[16]{};
        uint8_t positions[16]{};
        const uint32_t n = lockstep_owners_copy(ids, positions, 16);
        for (uint32_t i = 0; i < n; ++i)
            if (ids[i] == uid) { owner = positions[i]; break; }
    }
    if (owner >= kMaxPeers) return;
    auto& badge = g.inv_badge;
    badge.inventory = true;
    badge.owner_position = owner;
    badge.mine = owner == net_peer_pos();
    mem_read((uint8_t*)cat + 0x5C, &badge.sex, sizeof(badge.sex));
    uint8_t peers[kMaxPeers]{};
    if (net_peer_ids(peers, kMaxPeers) && owner < net_peer_count())
        strncpy_s(badge.owner_name, session_peer_name(peers[owner]), _TRUNCATE);
    g.inv_badge_at = GetTickCount64();
}

bool safe_unequip_to(void* cat, void* item, int list, bool* out) {
    __try { *out = g.unequip(cat, item, list, 0); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// CLIENT: the host's gear moves, done here with the same items. From inside this
// game's gear screen update, as the host's own were.
bool apply_gear() {
    bool any = false;
    for (uint32_t i = 0; i < g.gear_n; ++i) {
        const State::Gear& e = g.gear[i];
        void* cat = cat_by_key(e.cat);
        if (!cat) { log_line("CLASSPICK", "!! no cat %016llx here for '%s'", (unsigned long long)e.cat, e.name); continue; }
        bool ok = false;
        if (e.on) {
            void* found = find_item(e.item, e.name);
            if (!found) { log_line("CLASSPICK", "!! '%s' is not in this game's inventory", e.name); continue; }
            if (!safe_equip(cat, found, e.list, &ok) || !ok)
                log_line("CLASSPICK", "!! the game would not put '%s' on here", e.name);
            else {
                any = true;
                log_line("CLASSPICK", "<- the host put '%s' on, as on its screen", e.name);
            }
        } else {
            // The slot wearing it: by id, else by key.
            uint8_t* slot = nullptr;
            uint8_t* by_key = nullptr;
            for (uint32_t k = 0; k < kClassPickSlots && !slot; ++k) {
                uint8_t* s = (uint8_t*)cat + kCat_Slots + k * kSlot_Stride;
                uint64_t id = kFree;
                char key[48] = {};
                if (!mem_read(s, &id, sizeof(id)) || id == kFree) continue;
                mem_read_std_string(s + kItem_Key, key, sizeof(key));
                if (strcmp(key, e.name) != 0) continue;
                if (id == e.item) slot = s;
                else if (!by_key) by_key = s;
            }
            if (!slot) slot = by_key;
            if (!slot) { log_line("CLASSPICK", "!! '%s' is not on that cat here", e.name); continue; }
            if (!safe_unequip_to(cat, slot, e.list, &ok) || !ok)
                log_line("CLASSPICK", "!! the game would not take '%s' off here", e.name);
            else {
                any = true;
                log_line("CLASSPICK", "<- the host took '%s' off, as on its screen", e.name);
            }
        }
    }
    g.gear_n = 0;
    // Moved here by the host: not this player's edit for the bag sync to send.
    if (any) follow_edit_rebase();
    return any;
}

void apply_equips() {
    for (uint32_t i = 0; i < g.equipped; ++i)
        g.equips[i].off ? apply_unequip(g.equips[i]) : apply_equip(g.equips[i]);
    g.equipped = 0;
}

void close_menu(const char* why) {
    if (g.open_sent) {
        send(kChoiceClassEnd, 0, 0, 0, 0, nullptr);
        log_line("CLASSPICK", "%s", why);
    }
    g.open_sent = false;
    g.sent_hash = 0;
    g.phase     = 0;
    ready = RunReady{};
}

void forget_cats() {
    g.claimed_for = nullptr;
    g.cats        = 0;
    g.queued      = 0;
    g.equipped    = 0;
    g.chooser     = nullptr;
    g.gear_ready_for = nullptr;
    g.gear_seen   = false;
    g.chooser_gone_at = 0;
}

// Two screens, as the game has them: the collars while the chooser is up, then
// the gear while the inventory screen it opens next is up. The cats the chooser
// handed out are kept between the two.
void host_pump() {
    const uint64_t now = GetTickCount64();
    // The owner table, for the client's backpack.
    static uint64_t owners_at = 0;
    if (now - owners_at > 2000 && net_active() && net_peer_count() >= 2 && in_a_run()) {
        owners_at = now;
        uint64_t ids[16];
        uint8_t  pos[16];
        const uint32_t n = lockstep_owners_copy(ids, pos, 16);
        for (uint32_t i = 0; i < n; ++i) {
            ChoiceMsg m{};
            m.kind = kChoiceRunOwner;
            m.cat  = ids[i];
            m.aux  = pos[i];
            net_send_choice(m);
        }
    }
    // The friend's backpack moves, with this game's backpack down (up, they go
    // from inside its update, see inv_tick).
    if (g.equipped && !inv_up() && g.phase != 2 && run_gear()) apply_equips();
    uint8_t phase = 0;
    const bool adventure_gear_up = g.adventure_gear && g.inv_screen == g.adventure_gear && inv_up();
    // Not the backpack on the map, nor anything in a fight: those are the run's
    // own inventory, which the cat sync already carries.
    // Not the backpack opened on the run's map either: the map stops ticking
    // under it, and taken for the House defense's gear screen it locked the
    // friend's backpack shut (its confirm is this screen's close; 2026-11-07).
    if (!chooser_up() && !g.cats && inv_up() && g.inv_screen != g.run_backpack &&
        now - g.run_tried_at > kScanMs &&
        (adventure_gear_up || (!follow_on_map() && !combatlock_menu_live() && !leave_scene_up("Map")))) {
        g.run_tried_at = now;
        if (claim_run()) g.chooser_gone_at = now;
    }
    if (chooser_up()) {
        phase = 1;
        g.chooser_gone_at = 0;
        g.gear_seen       = false;
    } else if (g.cats || adventure_gear_up) {
        if (!g.chooser_gone_at) {
            g.chooser_gone_at = now;
            g.queued          = 0;
            close_menu("the class chooser closed -- the gear comes on the next screen");
        }
        if (inv_up()) {
            phase       = 2;
            g.gear_seen = true;
        } else if (g.gear_seen || now - g.chooser_gone_at > kGearWaitMs) {
            close_menu(g.gear_seen ? "the gear screen closed" : "no gear screen came up");
            forget_cats();
            return;
        }
    } else {
        if (g.open_sent) close_menu("the class chooser closed");
        g.chooser = nullptr;
        return;
    }
    if (!vote_on() || !phase) return;
    // See embark. Still up a moment later, the embark asked about a collarless
    // cat and was told no: the chooser goes on, and so does its list.
    if (phase == 1 && g.embarking == g.chooser) {
        if (now - g.embarking_at < 1500) return;
        g.embarking = nullptr;
    }
    if (phase == 1) {
        if (g.claimed_for != g.chooser) claim(g.chooser);
        if (!g.cats) return;
        for (uint32_t i = 0; i < g.queued; ++i) apply(g.queue[i]);
        g.queued = 0;
    }
    if (g.sent_hash && g.phase == phase && now - g.scanned_at < kScanMs) return;
    g.scanned_at = now;
    publish(phase);
}

} // namespace

// ---------------------------------------------------------------------------

void classpick_begin_defense(const uint64_t* keys, uint32_t count) {
    if (!net_active() || net_peer_count() < 2 || !keys || !count || count > kClassPickCats) return;
    // The defense entry receives the actual selected keys. The previous run's
    // director list and battle flag can still be present here, even in the House.
    // Do not infer the new party or screen type from either of them.
    defense_entry_at = GetTickCount64();
    if (net_role() != NetRole::Host) return;
    uint64_t ids[kClassPickCats]{};
    void* party[kClassPickCats]{};
    for (uint32_t i = 0; i < count; ++i) {
        void* cat = cat_by_key(keys[i]);
        if (!cat || !mem_read(cat, &ids[i], sizeof(ids[i])) || !ids[i]) {
            log_line("CLASSPICK", "!! defense party key %016llx could not be resolved",
                     (unsigned long long)keys[i]);
            return;
        }
        party[i] = cat;
    }
    close_menu("starting House defense with a new party");
    forget_cats();
    for (uint32_t i = 0; i < count; ++i) {
        g.key[i] = keys[i];
        g.uid[i] = ids[i];
        read_wstring((uint8_t*)party[i] + kCat_Name, g.name[i], sizeof(g.name[i]));
        log_line("CLASSPICK", "defense key %016llx id=%016llx box picker=%d",
                 (unsigned long long)keys[i], (unsigned long long)ids[i], startrun_box_picker(keys[i]));
    }
    g.cats = count;
    pin_friend_picks(ids, count);
    lockstep_claim_cats(ids, count, g.owner);
    for (uint32_t i = 0; i < count; ++i) {
        ChoiceMsg m{};
        m.kind = kChoiceRunOwner;
        m.cat = ids[i];
        m.aux = g.owner[i];
        net_send_choice(m);
        log_line("CLASSPICK", "defense cat '%s' (%016llx) -> player %u", g.name[i],
                 (unsigned long long)ids[i], (unsigned)g.owner[i]);
    }
}

// THE CAT'S ICON. The cat card's icon picker (catinfo, "icon_selecter") gives
// each icon a lambda, vftable 0xEDBFC0, holding the card at +8 and the icon's
// index at +0x10; its _Do_call (0x1400EDA60) takes the card's cat (a HouseCat
// at +0x78, checked against its generation at +0x80; its key at +0x80) and
// writes the icon's name -- std::string #index of the card's +0xB8 list -- into
// that cat's CatData+0x38 with std::string::assign (0x1400520D0). Each game
// keeps its own House, so a friend's icon never reached the host's save and was
// gone with the next reload (2026-11-14). Either player's pick goes to the other
// by the cat's key and name, and is written the same way there.
constexpr uintptr_t kRva_IconClickSlot = 0xEDBFC0 + 2 * 8;
constexpr uintptr_t kRva_IconClick     = 0xEDA60;
constexpr uintptr_t kRva_StrAssign     = 0x520D0;
const uint8_t kStrAssignHead[8]        = { 0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C };
constexpr uintptr_t kCard_Cat     = 0x78;
constexpr uintptr_t kCard_CatGen  = 0x80;
constexpr uintptr_t kCard_Icons   = 0xB8;
constexpr uintptr_t kHouseCat_Key = 0x80;
constexpr uintptr_t kCatData_Icon = 0x38;
using fn_assign = void* (__fastcall*)(void*, const char*, size_t);
fn_this   o_icon_click = nullptr;
fn_assign str_assign   = nullptr;

void* __fastcall icon_click(void* closure, void* b, void* c, void* d) {
    if (!net_active() || net_peer_count() < 2) return o_icon_click(closure, b, c, d);
    uint8_t* card = nullptr;
    int32_t  idx  = -1;
    uint8_t* hc   = nullptr;
    uint64_t gen = 0, have = 1, key = 0;
    uint8_t* icons = nullptr;
    char     name[48] = {};
    if (!mem_read((const uint8_t*)closure + 8, &card, sizeof(card)) || !card ||
        !mem_read((const uint8_t*)closure + 0x10, &idx, sizeof(idx)) || idx < 0 ||
        !mem_read(card + kCard_Cat, &hc, sizeof(hc)) || !hc ||
        !mem_read(card + kCard_CatGen, &gen, sizeof(gen)) ||
        !mem_read(hc - 8, &have, sizeof(have)) || have != gen ||
        !mem_read(hc + kHouseCat_Key, &key, sizeof(key)) || !key ||
        !mem_read(card + kCard_Icons, &icons, sizeof(icons)) || !icons ||
        !mem_read_std_string(icons + (uintptr_t)idx * 0x20, name, sizeof(name)))
        return o_icon_click(closure, b, c, d);
    void* r = o_icon_click(closure, b, c, d);
    ChoiceMsg m{};
    m.kind = kChoiceCatIcon;
    m.cat  = key;
    strncpy_s(m.name, name, _TRUNCATE);
    net_send_choice(m);
    log_line("CLASSPICK", "-> cat %016llx wears the icon '%s', for the other player's House",
             (unsigned long long)key, name);
    return r;
}

bool safe_assign(void* str, const char* text) {
    __try { str_assign(str, text, strlen(text)); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void watch_icons(uintptr_t base) {
    if (memcmp((const void*)(base + kRva_StrAssign), kStrAssignHead, 8) != 0) {
        log_line("CLASSPICK", "!! the string assign moved -- cat icons stay on each screen");
        return;
    }
    str_assign = (fn_assign)(base + kRva_StrAssign);
    patch(base, kRva_IconClickSlot, kRva_IconClick, (void*)&icon_click, o_icon_click, "the cat icon picker");
}

void classpick_set_base(uintptr_t base) {
    if (!o_icon_click) watch_icons(base);
    if (g.o_tick) return;
    if (memcmp((const void*)(base + kRva_TagClick), kTagClickPrologue,
               sizeof(kTagClickPrologue)) != 0) {
        log_line("CLASSPICK", "!! the collar click moved -- the other player cannot pick collars");
        return;
    }
    g.click = (fn_click)(base + kRva_TagClick);
    if (memcmp((const void*)(base + kRva_PartList), kPartListPrologue, 8) == 0)
        g.parts = (fn_parts)(base + kRva_PartList);
    else
        log_line("CLASSPICK", "!! the cat's part list moved -- no mutations for the other player");
    if (memcmp((const void*)(base + kRva_CatLookup), kLookupPrologue, 8) == 0)
        g.lookup = (fn_lookup)(base + kRva_CatLookup);
    else
        log_line("CLASSPICK", "!! the cat lookup moved -- the other player's gear has no cat to go on");
    g.base  = base;
    if (memcmp((const void*)(base + kRva_Equip), kEquipPrologue, 8) == 0 &&
        memcmp((const void*)(base + kRva_ItemKind), kKindPrologue, 8) == 0 &&
        memcmp((const void*)(base + kRva_SlotLocked), kLockedPrologue, 8) == 0) {
        g.equip  = (fn_equip)(base + kRva_Equip);
        g.kind   = (fn_kind)(base + kRva_ItemKind);
        g.locked = (fn_locked)(base + kRva_SlotLocked);
        hook_slot_locked(base);
        if (memcmp((const void*)(base + kRva_Unequip), kUnequipPrologue, 8) == 0)
            g.unequip = (fn_unequip)(base + kRva_Unequip);
        else
            log_line("CLASSPICK", "!! the unequip call moved -- the other player cannot take items off");
        if (g.unequip) hook_gear(base);
    } else {
        log_line("CLASSPICK", "!! the equip calls moved -- the other player cannot pick items");
    }
    if (!patch(base, kRva_TagTickSlot, kRva_TagTick, (void*)&tag_tick, g.o_tick,
               "the collar box"))
        return;
    patch(base, kRva_TagClickSlot, kRva_TagClickCall, (void*)&tag_click, g.o_click,
          "the collar click");
    patch(base, kRva_EmbarkSlot, kRva_Embark, (void*)&embark, g.o_embark,
          "the embark button");
    void* confirm = (void*)(base + kRva_GearConfirm);
    if (memcmp(confirm, kGearConfirmHead, sizeof(kGearConfirmHead)) != 0 ||
        MH_CreateHook(confirm, (void*)&gear_confirm, (void**)&o_gear_confirm) != MH_OK ||
        MH_EnableHook(confirm) != MH_OK) {
        o_gear_confirm = nullptr;
        log_line("CLASSPICK", "!! could not hook native gear confirmation");
    }
    void* init = (void*)(base + kRva_InvInit);
    if (memcmp(init, kInvInitHead, sizeof(kInvInitHead)) != 0 ||
        MH_CreateHook(init, (void*)&inv_init, (void**)&o_inv_init) != MH_OK ||
        MH_EnableHook(init) != MH_OK) {
        o_inv_init = nullptr;
        log_line("CLASSPICK", "!! could not hook gear initialization for the host's class abilities");
    }
    if (!patch(base, kRva_InvScreenSlot, kRva_InvScreenTick, (void*)&inv_tick, g.o_inv,
               "the inventory screen"))
        log_line("CLASSPICK", "!! so the other player cannot put gear on their cats");
}

// CLIENT, its own chooser: the host's cats' collars as the host has them. Only
// tags a host cat wears or wore here are touched; this player's own picks are
// theirs, and the host takes them as from the mod's window.
// The class a cat wears on this chooser, "" for none, and which tag.
int wears_here(void* const* tags, uint32_t n, uint64_t key, char* cls, size_t cap) {
    cls[0] = 0;
    for (uint32_t t = 0; t < n; ++t)
        if (tag_cat(tags[t]) == key) {
            mem_read_std_string((const uint8_t*)tags[t] + kTag_Class, cls, cap);
            return (int)t;
        }
    return -1;
}

// ...and on the host's, by its last list.
const char* wears_there(uint64_t key) {
    for (uint32_t t = 0; t < g.view.tags; ++t)
        if (g.view.tag_holder[t] == key) return g.view.tag_name[t];
    return "";
}

void mirror_host() {
    if (!client_chooser() || !g.active || g.view.phase != 1) return;
    const uint64_t now = GetTickCount64();
    if (now - g.mirrored_at < kScanMs) return;
    g.mirrored_at = now;
    void* tags[kClassPickTags];
    const uint32_t n = read_tags(g.chooser, tags);
    // Only against a list of the host's chooser that is up: as it closes (the
    // host confirmed) the list empties, and read as "no collars" it took every
    // host cat's off here (2026-11-05).
    if (!g.view.tags || n != g.view.tags) return;
    for (uint32_t c = 0; c < g.view.cats; ++c) {
        const uint64_t key = g.view.cat_key[c];
        char here[48];
        const int worn = wears_here(tags, n, key, here, sizeof(here));
        const char* there = wears_there(key);
        if (strcmp(here, there) == 0) continue;
        if (g.view.cat_mine[c]) {
            // This player's cat: the host's screen has it otherwise -- say again.
            if (now - g.wear_sent_at > 1000) {
                g.wear_sent_at = now;
                send_wear(key);
            }
            continue;
        }
        // The host's cat: as on the host's screen. Off, or a free collar of its class.
        int t = -1;
        if (!there[0]) t = worn;
        else {
            for (uint32_t i = 0; i < n && t < 0; ++i) {
                char cls[48] = {};
                mem_read_std_string((const uint8_t*)tags[i] + kTag_Class, cls, sizeof(cls));
                if (strcmp(cls, there) == 0 && tag_cat(tags[i]) == kFree) t = (int)i;
            }
        }
        if (t < 0) continue;
        click_as(tags[t], key);
        log_line("CLASSPICK", "<- the host's cat wears %s, as on the host's screen",
                 there[0] ? there : "no collar");
        return;   // one a look: the next look sees what it did
    }
}

// CLIENT: the host confirmed its collars, so this game's chooser confirms too and
// goes on to its own gear screen. Use the accepted callback of the collarless
// popup: the host has already answered it if there were any bare cats.
void follow_embark() {
    if (g.embark_for != g.chooser) { g.embark_for = g.chooser; g.embark_due = false; }
    if (!client_chooser() || !g.active || g.view.phase != 2 || g.embark_due ||
        !gear_cats_required || !o_inv_init || gear_cat_count != g.view.cats ||
        gear_cat_count != gear_cat_expected || !gear_cat_count) return;
    for (uint32_t c = 0; c < g.view.cats; ++c) {
        bool found = false;
        for (uint32_t i = 0; i < gear_cat_count; ++i)
            found |= gear_cats[i].id == g.view.cat_key[c];
        if (!found) return;
    }
    const void* accept = (const void*)(g.base + kRva_AcceptCollars);
    if (memcmp(accept, kAcceptCollarsHead, sizeof(kAcceptCollarsHead)) != 0) return;
    g.embark_due = true;
    if (g_embark_rng_at && GetTickCount64() - g_embark_rng_at < 120000) {
        if (uint64_t* s = rng_global_stream()) {
            memcpy(s, g_embark_rng, sizeof(g_embark_rng));
            log_line("CLASSPICK", "this game's confirm draws the class abilities from the host's stream");
        }
        g_embark_rng_at = 0;
    }
    ((fn_click)accept)(g.chooser);
    log_line("CLASSPICK", "<- the host confirmed its collars -- this game's chooser confirms too");
}

// THE OTHER PLAYER'S BACKPACK. A player on the map waited on a partner who was
// in the backpack with nothing on screen to say so (2026-11-14): each player
// tells the other when theirs is open in a run, and the map shows a note.
uint64_t g_peer_pack_at = 0;

void say_backpack() {
    static bool     was = false;
    static uint64_t at  = 0;
    const bool open = net_active() && net_peer_count() >= 2 && in_a_run() && inv_up();
    const uint64_t now = GetTickCount64();
    if (open == was && (!open || now - at < 1000)) return;
    was = open;
    at  = now;
    ChoiceMsg m{};
    m.kind  = kChoiceBackpack;
    m.index = open ? 1 : 0;
    net_send_choice(m);
}

void classpick_pump() {
    if (inv_initializing) return;
    assign_new_run_cats();
    say_backpack();
    if (!g.o_tick || !g.o_click) return;
    if (!shared_start()) {
        ready = RunReady{};
        if (gear_cat_count) clear_gear_cats();
        gear_cats_required = false;
    }
    if (net_role() == NetRole::Host) { host_pump(); return; }
    if (g.gear_n && !inv_up() && run_gear()) apply_gear();
    mirror_host();
    if (g.active && GetTickCount64() - g.last_end > kStaleMs) {
        g.active = false;
        ready = RunReady{};
        log_line("CLASSPICK", "the host stopped sending its class chooser");
    }
}

void classpick_on_run_restart() {
    ready = RunReady{};
    clear_gear_cats();
    gear_cats_required = false;
    gear_cats_applied = false;
    gear_cats_failed = false;
    authorized_gear_exit = nullptr;
    forget_cats();
    g.inv_screen = nullptr;
    g.inv_at = 0;
    g.adventure_gear = nullptr;
    g.run_backpack = nullptr;
    g.embark_due = false;
    g.embark_for = nullptr;
    g.embarking = nullptr;
    g.active = false;
    g.phase = 0;
    g.open_sent = false;
    g.sent_hash = 0;
    g.gear_n = 0;
    g.view = ClassPickView{};
    g.building = ClassPickView{};
}

bool classpick_peer_in_backpack() {
    return g_peer_pack_at && GetTickCount64() - g_peer_pack_at < 2500;
}

void classpick_on_gearcat(CatDataMsg& m, uint8_t from) {
    if (from != kHostPeer || net_role() == NetRole::Host || !gear_cats_required ||
        !m.data || !m.id || gear_cat_count == gear_cat_expected) return;
    for (uint32_t i = 0; i < gear_cat_count; ++i)
        if (gear_cats[i].id == m.id) return;
    // A push from before the collars may already be waiting for the map.
    catsync_drop_pending_cat(m.id);
    gear_cats[gear_cat_count++] = m;
    m.data = nullptr;   // consumed by inv_init or the next batch
}

bool classpick_on_message(const ChoiceMsg& m, uint8_t from) {
    const bool host = net_role() == NetRole::Host;
    if (m.kind == kChoiceRunReadyState) {
        if (!host && from == kHostPeer && (m.index == 1 || m.index == 2) && m.node_seed &&
            m.count >= 2 && m.count <= kMaxPeers && m.aux <= m.count) {
            if (ready.id != m.node_seed) {
                ready = RunReady{};
                if (m.index == 1) g.embark_due = false;
                else g.host_gear_closed = false;
            }
            ready.id = m.node_seed;
            ready.phase = m.index;
            ready.count = m.aux;
            ready.total = m.count;
        }
        return true;
    }
    if (m.kind == kChoiceRunReadyVote) {
        if (!host || !ready.id || ready.id != m.node_seed || ready.phase != m.index ||
            from == kHostPeer || from == kNoPeer || m.aux > 1 || ready.attempted_at ||
            ready.voted[from] == (m.aux != 0)) return true;
        uint8_t peers[kMaxPeers];
        if (!net_peer_ids(peers, kMaxPeers)) return true;
        for (uint32_t i = 0; i < net_peer_count(); ++i) {
            if (peers[i] != from) continue;
            ready.voted[from] = m.aux != 0;
            publish_ready();
            log_line("CLASSPICK", "peer %u %s %s (%u/%u)", (unsigned)from,
                     m.aux ? "confirmed" : "withdrew confirmation for",
                     ready.phase == 1 ? "collars" : "gear", ready.count, ready.total);
            break;
        }
        return true;
    }
    if (m.kind == kChoiceGearCatBatch) {
        if (!host && from == kHostPeer && m.count && m.count <= kClassPickCats) {
            clear_gear_cats();
            gear_cat_expected = m.count;
            gear_cats_required = true;
            gear_cats_applied = false;
            gear_cats_failed = false;
        }
        return true;
    }
    if (m.kind == kChoiceEmbarkRng) {
        unsigned long long w2 = 0, w3 = 0;
        if (!host && from == kHostPeer && sscanf_s(m.name, "%16llx%16llx", &w2, &w3) == 2) {
            g_embark_rng[0] = m.node_seed;
            g_embark_rng[1] = m.cat;
            g_embark_rng[2] = w2;
            g_embark_rng[3] = w3;
            g_embark_rng_at = GetTickCount64();
        }
        return true;
    }
    if (m.kind == kChoiceGearDone) {
        // The run's backpack is the same screen with the same way out: the
        // host's closed backpack shut the friend's too (2026-11-14). Only the
        // gear screen that mirrors the host's collar chooser follows.
        if (!host && from == kHostPeer && g.active && g.view.phase == 2) {
            g.host_gear_closed    = true;
            g.host_gear_closed_at = GetTickCount64();
            if (GetTickCount64() - g.inv_at > 1000)
                log_line("CLASSPICK", "!! the host left its gear screen, and no gear screen of this game's"
                                      " has updated for %llu ms -- it cannot leave with the host's",
                         (unsigned long long)(GetTickCount64() - g.inv_at));
        }
        return true;
    }
    if (m.kind == kChoiceCatIcon) {
        if (from == net_self() || from == kNoPeer || !m.cat) return true;
        void* cat = cat_by_key(m.cat);
        const bool ok = cat && str_assign && safe_assign((uint8_t*)cat + kCatData_Icon, m.name);
        if (ok) house_refresh_cat_icon(m.cat);
        log_line("CLASSPICK", ok ? "<- cat %016llx wears the icon '%s', as the other player put it"
                                 : "!! cat %016llx's icon '%s' could not be put on here",
                 (unsigned long long)m.cat, m.name);
        return true;
    }
    if (m.kind == kChoiceBackpack) {
        g_peer_pack_at = m.index ? GetTickCount64() : 0;
        return true;
    }
    if ((m.kind < kChoiceClassCat || m.kind > kChoiceClassEquip) &&
        m.kind != kChoiceClassStats && m.kind != kChoiceClassUnequip && m.kind != kChoiceClassMuts &&
        m.kind != kChoiceClassBonus && m.kind != kChoiceClassWear &&
        m.kind != kChoiceGearOn && m.kind != kChoiceGearOff && m.kind != kChoiceRunOwner)
        return false;
    if (m.kind == kChoiceRunOwner) {
        if (!host) lockstep_owner_put(m.cat, (uint8_t)m.aux);
        return true;
    }

    if (m.kind == kChoiceClassPick || m.kind == kChoiceClassWear) {
        if (!host) return true;
        // A newer state for the same cat replaces one not applied yet.
        Pick* p = nullptr;
        if (m.kind == kChoiceClassWear)
            for (uint32_t i = 0; i < g.queued; ++i)
                if (g.queue[i].state && g.queue[i].key == m.cat) p = &g.queue[i];
        if (!p && g.queued < 8) p = &g.queue[g.queued++];
        if (p) {
            p->key   = m.cat;
            p->tag   = m.index;
            p->state = m.kind == kChoiceClassWear;
            strncpy_s(p->name, m.name, _TRUNCATE);
        }
        return true;
    }
    if (m.kind == kChoiceClassUnequip) {
        if (!host || !g.unequip) return true;
        if (g.equipped < 8) {
            Equip& e = g.equips[g.equipped++];
            e = Equip{};
            e.key  = m.cat;
            e.kind = (uint8_t)(m.aux & 0xFF);
            // A list given (the client's own gear screen) is +1; the mod's window
            // gives none, and its items go to the storage.
            e.list = (m.aux >> 8) ? (uint8_t)((m.aux >> 8) - 1) : kUnequipList;
            e.off  = true;
        }
        return true;
    }
    if (m.kind == kChoiceClassEquip) {
        if (!host || !g.equip) return true;
        if (g.equipped < 8) {
            Equip& e = g.equips[g.equipped++];
            e = Equip{};
            e.key  = m.cat;
            e.item = m.node_seed;
            e.list = (uint8_t)(m.aux >> 8);
            e.kind = (uint8_t)(m.aux & 0xFF);
            strncpy_s(e.name, m.name, _TRUNCATE);
        }
        return true;
    }
    if (host || from != kHostPeer) return true;

    ClassPickView& b = g.building;
    if (m.kind == kChoiceClassItem && m.index < kClassPickItems) {
        b.items = m.count < kClassPickItems ? m.count : kClassPickItems;
        b.item_id[m.index]   = m.cat;
        b.item_kind[m.index] = (uint8_t)(m.aux & 0xFF);
        b.item_list[m.index] = (uint8_t)(m.aux >> 8);
        strncpy_s(b.item_name[m.index], m.name, _TRUNCATE);
        return true;
    }
    if (m.kind == kChoiceClassStats) {
        if (m.index < kClassPickCats) {
            int16_t* s = b.stat[m.index];
            for (uint32_t i = 0; i < 4; ++i) s[i] = (int16_t)(m.node_seed >> (16 * i));
            s[4] = (int16_t)(m.aux & 0xFFFF);
            s[5] = (int16_t)(m.aux >> 16);
            s[6] = (int16_t)(m.count & 0xFFFF);
            b.have_stats[m.index] = true;
        }
        return true;
    }
    if (m.kind == kChoiceClassSlot) {
        if (m.index < kClassPickCats && m.count < kClassPickSlots)
            strncpy_s(b.slot_name[m.index][m.count], m.name, _TRUNCATE);
        return true;
    }
    if (m.kind == kChoiceGearOn || m.kind == kChoiceGearOff) {
        if (!host && g.gear_n < 64) {
            State::Gear& e = g.gear[g.gear_n++];
            e.on   = m.kind == kChoiceGearOn;
            e.cat  = m.cat;
            e.item = m.node_seed;
            e.list = (uint8_t)(m.aux & 0xFF);
            strncpy_s(e.name, m.name, _TRUNCATE);
        }
        return true;
    }
    if (m.kind == kChoiceClassBonus) {
        if (!host && m.index < kClassPickCats) {
            int16_t* s = b.bonus[m.index];
            for (uint32_t i = 0; i < 4; ++i) s[i] = (int16_t)(m.node_seed >> (16 * i));
            s[4] = (int16_t)(m.aux & 0xFFFF);
            s[5] = (int16_t)(m.aux >> 16);
            s[6] = (int16_t)(m.count & 0xFFFF);
        }
        return true;
    }
    if (m.kind == kChoiceClassMuts) {
        if (!host && m.index < kClassPickCats) strncpy_s(b.muts[m.index], m.name, _TRUNCATE);
        return true;
    }
    if (m.kind == kChoiceClassCat && m.index < kClassPickCats) {
        b.cats = m.count < kClassPickCats ? m.count : kClassPickCats;
        b.muts[m.index][0] = 0;
        memset(b.bonus[m.index], 0, sizeof(b.bonus[m.index]));
        b.cat_key[m.index]  = m.cat;
        b.cat_mine[m.index] = m.aux == net_peer_pos();
        b.cat_owner[m.index] = m.aux < kMaxPeers ? (uint8_t)m.aux : 0xFF;
        strncpy_s(b.cat_name[m.index], m.name, _TRUNCATE);
    } else if (m.kind == kChoiceClassTag && m.index < kClassPickTags) {
        b.tags = m.count < kClassPickTags ? m.count : kClassPickTags;
        b.tag_holder[m.index] = m.cat;
        strncpy_s(b.tag_name[m.index], m.name, _TRUNCATE);
    } else if (m.kind == kChoiceClassEnd) {
        if (m.aux) {
            if (!g.active || g.view.phase != m.aux)
                log_line("CLASSPICK", m.aux == 1
                    ? "the host's class chooser is up -- pick your cats' collars in the panel"
                    : "the host's gear screen is up -- dress your cats in the panel");
            b.phase    = (uint8_t)m.aux;
            g.view     = b;
            g.active   = true;
            g.last_end = GetTickCount64();
            if (m.aux == 1 && gear_cats_required) {
                clear_gear_cats();
                gear_cats_required = false;
            }
        } else {
            if (g.active) log_line("CLASSPICK", g.view.phase == 2 ? "the host's gear screen closed"
                                                                  : "the host embarked");
            // Closed is not left: Esc closes it too, back to the collars, and the
            // friend went on to ActSelection alone (2026-11-14). The host says
            // when it really leaves (kChoiceGearDone).
            if (g.view.phase == 2) {
                clear_gear_cats();
                gear_cats_required = false;
            }
            g.active = false;
            ready = RunReady{};
        }
        b = ClassPickView{};
    }
    return true;
}

bool classpick_current_cat_badge(ClassCatBadgeView& out) {
    out = ClassCatBadgeView{};
    if (!net_active()) return false;
    if (inv_up()) {
        if (!g.inv_badge_at || GetTickCount64() - g.inv_badge_at >= kGoneMs) return false;
        out = g.inv_badge;
        return true;
    }
    if (!chooser_up()) return false;
    uint64_t key = 0;
    if (!mem_read((const uint8_t*)g.chooser + kCh_Current, &key, sizeof(key)) ||
        key == kFree) return false;
    if (net_role() == NetRole::Host) {
        if (g.phase != 1 || g.claimed_for != g.chooser) return false;
        const int ci = cat_index(key);
        if (ci < 0 || g.owner[ci] >= kMaxPeers) return false;
        out.owner_position = g.owner[ci];
    } else {
        if (!g.active || g.view.phase != 1) return false;
        for (uint32_t i = 0; i < g.view.cats; ++i)
            if (g.view.cat_key[i] == key) { out.owner_position = g.view.cat_owner[i]; break; }
        if (out.owner_position >= kMaxPeers) return false;
    }
    out.mine = out.owner_position == net_peer_pos();
    uint8_t peers[kMaxPeers]{};
    if (net_peer_ids(peers, kMaxPeers) && out.owner_position < net_peer_count())
        strncpy_s(out.owner_name, session_peer_name(peers[out.owner_position]), _TRUNCATE);
    // Same CatData sex field used for the game's male/female symbol. Read the
    // local chooser's copies so no extra messages or registry calls are needed.
    const uint8_t *begin = nullptr, *end = nullptr;
    if (mem_read((const uint8_t*)g.chooser + kCh_CopyBegin, &begin, sizeof(begin)) &&
        mem_read((const uint8_t*)g.chooser + kCh_CopyEnd, &end, sizeof(end)) &&
        begin && (uintptr_t)end >= (uintptr_t)begin &&
        ((uintptr_t)end - (uintptr_t)begin) / kCat_Size <= kClassPickCats) {
        for (uintptr_t at = (uintptr_t)begin; at + kCat_Size <= (uintptr_t)end; at += kCat_Size) {
            uint64_t cat_key = 0;
            if (mem_read((const uint8_t*)at + kCat_Key, &cat_key, sizeof(cat_key)) && cat_key == key) {
                mem_read((const uint8_t*)at + 0x5C, &out.sex, sizeof(out.sex));
                break;
            }
        }
    }
    return true;
}

bool classpick_ready_badge(uint32_t& count, uint32_t& total) {
    if (!shared_start() || !ready.id || ready.transitioning) return false;
    if (net_role() == NetRole::Host) {
        if (g.phase != ready.phase) return false;
    } else if (!g.active || g.view.phase != ready.phase ||
               (ready.phase == 2 && (g.inv_screen != g.adventure_gear ||
                                     (gear_cats_required && !gear_cats_applied)))) {
        return false;
    }
    count = ready.count;
    total = ready.total;
    return true;
}

void classpick_hide_ready_note() {
    ready.transitioning = true;
}

bool classpick_allow_gear_exit(void* screen) {
    if (screen == g.run_backpack) return true;
    if (!shared_start() || net_role() != NetRole::Host ||
        (!advances_run(screen) && screen != g.adventure_gear)) return true;
    if (screen == authorized_gear_exit) {
        authorized_gear_exit = nullptr;
        return true;
    }
    g.adventure_gear = screen;
    if (ready.phase == 2 && ready.screen == screen) press_ready(2, screen);
    return false;
}

bool classpick_client_chooser_up() {
    // The chooser, and the gear screen after it: the cats are on screen in both.
    return client_chooser() ||
           (net_role() != NetRole::Host && net_active() && g.active && g.view.phase == 2) ||
           (net_role() != NetRole::Host && inv_up());
}

bool classpick_view(ClassPickView& out) {
    if (!g.active || net_role() == NetRole::Host) return false;
    // The collars are picked on this game's own screen when it has one.
    if (g.view.phase == 1 && chooser_up()) return false;
    if (g.view.phase == 2 && inv_up()) return false;
    out = g.view;
    return true;
}

void classpick_equip(uint64_t cat_key, uint32_t item) {
    if (!g.active || g.view.phase != 2 || item >= g.view.items) return;
    ChoiceMsg m{};
    m.kind      = kChoiceClassEquip;
    m.cat       = cat_key;
    m.node_seed = g.view.item_id[item];
    m.aux       = g.view.item_kind[item] | (g.view.item_list[item] << 8);
    strncpy_s(m.name, g.view.item_name[item], _TRUNCATE);
    net_send_choice(m);
    log_line("CLASSPICK", "-> '%s' for cat %016llx", m.name, (unsigned long long)cat_key);
}

void classpick_unequip(uint64_t cat_key, uint32_t kind) {
    if (!g.active || g.view.phase != 2 || kind >= kClassPickSlots) return;
    ChoiceMsg m{};
    m.kind = kChoiceClassUnequip;
    m.cat  = cat_key;
    m.aux  = kind;
    net_send_choice(m);
    log_line("CLASSPICK", "-> take slot %u off cat %016llx", kind, (unsigned long long)cat_key);
}

void classpick_pick(uint64_t cat_key, uint32_t tag) {
    if (!g.active || tag >= g.view.tags) return;
    send(kChoiceClassPick, tag, g.view.tags, 0, cat_key, g.view.tag_name[tag]);
    log_line("CLASSPICK", "-> the '%s' collar for cat %016llx", g.view.tag_name[tag],
             (unsigned long long)cat_key);
}

} // namespace mgmp
