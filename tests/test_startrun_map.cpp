// Exercise the real startup hooks: the map is generated before gear/act exit.
#include "../src/session/mgmp_startrun.cpp"

namespace mgmp {
void log_line(const char*, const char*, ...) {}
static NetRole role = NetRole::Client;
NetRole net_role() { return role; }
bool net_active() { return true; }
uint8_t net_peer_count() { return 2; }
bool net_send_choice(const ChoiceMsg&) { return true; }
uint8_t net_self() { return 1; }
uint8_t net_peer_pos() { return 1; }
bool net_peer_ids(uint8_t*, uint8_t) { return false; }
void net_set_choice_tap(void (*)(const ChoiceMsg&)) {}
void classpick_hide_ready_note() {}
static uint64_t defense_keys[8]{};
static unsigned defense_count = 0, prepared_at_native_entry = 0;
void classpick_begin_defense(const uint64_t* keys, uint32_t count) {
    defense_count = count;
    memcpy(defense_keys, keys, count * sizeof(uint64_t));
}
bool classpick_allow_gear_exit(void*) { return true; }
bool house_drag_remote_held(void*) { return false; }
void house_drag_remote_placed(void*) {}
uintptr_t addr_of_call(Call) { return 0; }
bool leave_on_house() { return false; }
bool leave_loading(const char**) { return false; }
void catsync_push_keys(const uint64_t*,uint32_t,const char*) {}
uint64_t stream[4] = {1,2,3,4};
uint64_t* rng_global_stream() { return stream; }
uint8_t director_data[0x5B0]{}, save_data[0x460]{};
void* director_ptr = director_data;
uintptr_t addr_of_data(DataSym) { return (uintptr_t)&director_ptr; }
static int seen_difficulty = -1;
static void __fastcall native_act(void*, int) {
    memcpy(&seen_difficulty,save_data+0x410,4);
}
static void* __fastcall native_tick(void*,void*,void*,void*) { return nullptr; }
static void* __fastcall native_gen(void* map,void*,void*,void*) { return map; }
static void __fastcall native_gear(void**) {}
static void* __fastcall native_defense(void*,void*,void*) {
    prepared_at_native_entry = defense_count;
    return nullptr;
}
static void* __fastcall native_realloc(void*,size_t bytes) {
    static uint64_t storage[8];
    return bytes <= sizeof(storage) ? storage : nullptr;
}

int exercise() {
    void* save = save_data;
    memcpy(director_data+0x5A8,&save,8);
    g.o_act = native_act; g.o_act_tick = native_tick; g.o_genmap = native_gen;
    ChoiceMsg begin{}; begin.kind = kChoiceRunStart;
    startrun_on_message(begin);
    uint8_t map[0x90]{}, node[0x140]{};
    void* nodes[] = {node}; void* data = nodes;
    uint32_t count = 1;
    memcpy(map+kMap_NodeCount,&count,4);
    memcpy(map+kMap_Nodes,&data,8);
    uint32_t n = 0;
    seed_box.hash = map_hash(map,n); seed_box.count = n;
    memcpy(seed_box.s,stream,sizeof(stream));
    seed_box.at = GetTickCount64();
    InitializeCriticalSection(&seed_cs); seed_cs_ready = 1; seed_box.ready = true;
    gen_map(map,nullptr,nullptr,nullptr);
    if (startrun_map_state()!=2) return 1;
    // Long collar/gear selection must not expire the verified map.
    g.map_matched_at = GetTickCount64()-180000;
    if (startrun_map_state()!=2) return 2;
    uint8_t gear[kScreen_CutSize+8]{};
    g.gear_done = native_gear;
    startrun_gear_closed(gear);
    if (startrun_map_state()!=2 || g.map_pending) return 7;
    ChoiceMsg act{}; act.kind=kChoiceRunAct; act.index=1;
    strcpy_s(act.name,"1 0 0");
    startrun_on_message(act);
    act_tick(nullptr,nullptr,nullptr,nullptr);
    if (seen_difficulty!=1 || startrun_map_state()!=2 || g.map_pending) return 3;
    startrun_map_kept();
    if (startrun_map_state()!=0) return 4;
    startrun_on_message(begin);
    if (startrun_map_state()!=1) return 5;
    // A newly generated mismatching map must revoke the previous answer.
    g.map_matched_at = GetTickCount64();
    seed_box.ready = true; ++seed_box.hash;
    gen_map(map,nullptr,nullptr,nullptr);
    if (startrun_map_state()!=0) return 6;
    // Defense bypasses collars: hand the actual selected keys to ownership
    // before native code opens gear, on both host and client.
    uint64_t selected[] = {0x25d,0x25c,0x259,0x25b};
    KeyVec party{4,4,selected};
    GameStr defense_map{}; make_str(defense_map,"terminator_1");
    g.o_defend = native_defense;
    role = NetRole::Host;
    defend_house(director_data,&defense_map,&party);
    if (prepared_at_native_entry != 4 || memcmp(defense_keys,selected,sizeof(selected))) return 8;
    role = NetRole::Client;
    defense_count = prepared_at_native_entry = 0;
    g.realloc_ = native_realloc;
    g.party_n = 4; memcpy(g.party,selected,sizeof(selected));
    strcpy_s(g.map,"terminator_1");
    defend_after_host();
    if (prepared_at_native_entry != 4 || memcmp(defense_keys,selected,sizeof(selected))) return 9;
    DeleteCriticalSection(&seed_cs);
    return 0;
}
}
int main() { return mgmp::exercise(); }
