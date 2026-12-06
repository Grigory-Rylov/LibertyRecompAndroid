// Cyrillic glyph lookup patch for the Russian translation.
//
// The retail glyph selector (sub_821F1EE0) resolves a byte to an atlas cell
// through a fixed 256-entry table per (font, bank). For cp1251 bytes whose
// cp1252 counterpart has no glyph in the stock atlas the table yields the '?'
// fallback cell, so Russian letters such as е/р/г/х/ч/ш/э/ю/я cannot render.
//
// This patch rewrites those entries once, before the first glyph is drawn, to
// point at spare atlas cells (rows 10-12 are unreferenced by FONTS.DAT). The
// matching Cyrillic glyphs are painted into those cells by the offline atlas
// builder, so nothing else in the engine needs to change.

#include <cstdint>

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/memory.h>
#include <rex/runtime.h>

#include "gta4_init.h"

namespace {
constexpr uint32_t kLookup = 0x82B990C0;  // 3 fonts x 3 banks x 256 bytes
constexpr uint32_t kLookupBytes = 9 * 256;

// cp1251 byte -> spare atlas cell. font3's sub2 bank needs 13 rare letters
// (Ъ Щ Ц Ы Ю ъ ы э ю я + gaps) relocated because byte-35 exits the atlas.
constexpr uint8_t kCyrillicCells[18][2] = {
    {0xD6, 163}, {0xD9, 164}, {0xDA, 165}, {0xDB, 166}, {0xDE, 167},
    {0xF3, 168}, {0xF4, 169}, {0xF5, 170}, {0xF6, 171}, {0xF7, 172},
    {0xF8, 176}, {0xF9, 173}, {0xFA, 174}, {0xFB, 175}, {0xFC, 177},
    {0xFD, 178}, {0xFE, 179}, {0xFF, 180},
};


void EnsurePatched(uint8_t* base) {
  if (base == nullptr)
    return;
  auto* entry = rex::memory::GuestPtr(base, kLookup);
  if (entry == nullptr)
    return;
  // font-id 1 (font3), bank 2 (sub2) -> row 5
  uint8_t* row = entry + 5 * 256;
  for (const auto& cell : kCyrillicCells)
    row[cell[0]] = cell[1];
}
}  // namespace

extern "C" void GTA4_FontCyrillicPatchApply(PPCContext& ctx, uint8_t* base) {
  EnsurePatched(base);
}
