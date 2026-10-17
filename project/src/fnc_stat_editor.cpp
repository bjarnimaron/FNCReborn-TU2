// [FNC-STATS] Live stat block for your Legacy Mode boxer, for Cheat Engine and similar tools.
//
// The game never keeps a boxer's stats at one address: every read copies the database row into a
// short-lived record, so memory scanners only ever find stale copies. Instead, FNCReborn.exe
// exports one fixed block, `fnc_stats` (normal little-endian 32-bit integers), and keeps it in
// sync through the game's own boxer-record functions:
//
//   * Whenever the game loads a boxer record (sub_82DA2080) for your Legacy boxer, values you
//     changed in the block since the last sync are written into the record (record +40 = set
//     field) and the record is saved (+68), the same path the XP packs use; then the block is
//     refreshed from the record (+28 = get field).
//   * Your boxer is the one the Legacy screens ask about: the boxer ID passed to
//     sub_82DC7B08 (GetBoxerInfoForSkillGrowth, used by the Calendar, Skills and Athleticism
//     screens). Before any of those screens has been opened, the fight's player boxer
//     (*(*0x82FE7FA4 + 0x29B10), the game's alias 98) is used.
//
// The values take effect the next time the game reads your boxer, e.g. when a Legacy screen is
// opened again. Values are clamped: skills 0..20, attributes 0..100, XP and money >= 0.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/ppc/func.h>

REXCVAR_DEFINE_BOOL(fnc_stat_editor, true, "Game",
                    "Keep the exported fnc_stats block in sync with your Legacy boxer (for Cheat Engine)");

extern "C" {
void __imp__sub_82DA2080(PPCContext& __restrict ctx, uint8_t* base);
void __imp__sub_82DC7B08(PPCContext& __restrict ctx, uint8_t* base);
}

namespace {

// Boxer table columns, in block order.
constexpr uint32_t kFields[] = {
    127, 128, 129, 130, 131, 132,  // strength, speed, endurance, conditioning, toughness, reflex
    133, 134,                      // cuts, swelling
    199, 235,                      // XP, money
    110, 111, 112, 113,            // jab head, straight head, jab body, straight body
    114, 115, 116, 117,            // left hook head, right hook head, left upper head, right upper head
    118, 119, 120, 121,            // left hook body, right hook body, left upper body, right upper body
    122, 123, 124, 125, 126,       // combinations, blocking, head movement, heart, chin
};
constexpr uint32_t kCount = sizeof(kFields) / sizeof(kFields[0]);

int32_t Clamp(uint32_t field, int32_t v) {
  if (field >= 110 && field <= 126) return std::clamp(v, 0, 20);
  if (field >= 127 && field <= 134) return std::clamp(v, 0, 100);
  return std::max(v, 0);
}

}  // namespace

// The exported block. Layout (all int32, little-endian):
//   +0x00 "FNCSTATS"   +0x08 version (1)   +0x0C boxer ID (0 = none yet)
//   +0x10 refresh count   +0x14 edits applied   +0x18, +0x1C reserved
//   +0x20 values[27] in kFields order
struct FncStatBlock {
  char magic[8];
  int32_t version;
  int32_t boxer_id;
  int32_t refreshes;
  int32_t edits_applied;
  int32_t reserved[2];
  int32_t values[kCount];
};
extern "C" __declspec(dllexport) volatile FncStatBlock fnc_stats = {
    {'F', 'N', 'C', 'S', 'T', 'A', 'T', 'S'}, 1, 0, 0, 0, {0, 0}, {}};

namespace {

constexpr uint32_t kCurrentBoxerHolder = 0x82FE7FA4;  // holder; current Legacy boxer ID at +0x29B10
constexpr uint32_t kCurrentBoxerOffset = 0x29B10;
constexpr uint32_t kRecGet = 28, kRecSet = 40, kRecSave = 68;

int32_t g_shadow[kCount];  // the values last written to the block by us
std::atomic<uint32_t> g_legacy_boxer{0};  // learned from the Legacy screens
std::mutex g_mutex;
thread_local bool t_busy = false;

inline uint32_t Ld(uint8_t* base, uint32_t a) {
  return __builtin_bswap32(*reinterpret_cast<volatile uint32_t*>(base + a + (a >= 0xE0000000u ? 0x1000u : 0u)));
}

uint32_t VCall(PPCContext& ctx, uint8_t* base, uint32_t obj, uint32_t off, uint32_t a = 0, uint32_t b = 0) {
  ctx.r3.u64 = obj;
  ctx.r4.u64 = a;
  ctx.r5.u64 = b;
  rex::runtime::ResolveIndirectFunction(Ld(base, Ld(base, obj) + off))(ctx, base);
  return ctx.r3.u32;
}

uint32_t CurrentBoxer(uint8_t* base) {
  if (uint32_t id = g_legacy_boxer.load()) return id;
  uint32_t holder = Ld(base, kCurrentBoxerHolder);
  return holder ? Ld(base, holder + kCurrentBoxerOffset) : 0;
}

void Sync(PPCContext& ctx, uint8_t* base, uint32_t record, uint32_t boxer_id) {
  // 1. Edits made in the block since our last refresh (only for the same boxer).
  int applied = 0;
  if (uint32_t(fnc_stats.boxer_id) == boxer_id) {
    for (uint32_t i = 0; i < kCount; ++i) {
      int32_t want = fnc_stats.values[i];
      if (want == g_shadow[i]) continue;
      int32_t v = Clamp(kFields[i], want);
      VCall(ctx, base, record, kRecSet, kFields[i], uint32_t(v));
      REXLOG_INFO("[FNC-STATS] boxer {} field {}: {} -> {}", boxer_id, kFields[i], g_shadow[i], v);
      ++applied;
    }
    if (applied) {
      VCall(ctx, base, record, kRecSave);
      fnc_stats.edits_applied = fnc_stats.edits_applied + applied;
    }
  }
  // 2. Refresh the block from the record.
  for (uint32_t i = 0; i < kCount; ++i) {
    int32_t v = int32_t(VCall(ctx, base, record, kRecGet, kFields[i]));
    g_shadow[i] = v;
    fnc_stats.values[i] = v;
  }
  if (uint32_t(fnc_stats.boxer_id) != boxer_id) {
    REXLOG_INFO("[FNC-STATS] fnc_stats now shows boxer {}", boxer_id);
  }
  fnc_stats.boxer_id = int32_t(boxer_id);
  fnc_stats.refreshes = fnc_stats.refreshes + 1;
}

}  // namespace

// Boxer record lookup: r3 = boxer ID -> r3 = record (interface pointer, may be 0).
extern "C" void sub_82DA2080(PPCContext& __restrict ctx, uint8_t* base) {
  uint32_t boxer_id = ctx.r3.u32;
  __imp__sub_82DA2080(ctx, base);
  uint32_t record = ctx.r3.u32;
  if (!record || t_busy || !REXCVAR_GET(fnc_stat_editor)) return;
  uint32_t current = CurrentBoxer(base);
  if (!current || boxer_id != current) return;  // only your boxer (alias 98 re-enters with the real ID)
  std::unique_lock lock(g_mutex, std::try_to_lock);
  if (!lock.owns_lock()) return;
  t_busy = true;
  PPCContext saved = ctx;
  Sync(ctx, base, record, boxer_id);
  ctx = saved;  // the caller gets the record and its registers back unchanged
  t_busy = false;
}

// GetBoxerInfoForSkillGrowth(this, boxer ID, out): the Legacy screens' boxer.
extern "C" void sub_82DC7B08(PPCContext& __restrict ctx, uint8_t* base) {
  uint32_t boxer_id = ctx.r4.u32;
  if (boxer_id && boxer_id != 98 && boxer_id != 99 && g_legacy_boxer.exchange(boxer_id) != boxer_id) {
    REXLOG_INFO("[FNC-STATS] Legacy boxer is {}", boxer_id);
  }
  __imp__sub_82DC7B08(ctx, base);
}
