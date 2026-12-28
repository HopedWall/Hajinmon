// doa4 - custom message for the signs of two arenas (--stage_message).
//
// "Congratulations on the Xbox 360 Launch!" is a picture: a texture without
// smaller copies in the stage files (in stg.afs), different in each arena. It
// is replaced in memory when the game prepares the resources of a file it has
// just read, before anything uses them.

#include "stage_message.h"

#include <bit>
#include <cstring>
#include <string>

#include <rex/cvar.h>
#include <rex/logging/macros.h>
#include <rex/ppc.h>
#include <rex/system/kernel_state.h>

REXCVAR_DEFINE_STRING(stage_message, "", "Game",
                      "Message of the arena signs that congratulate on the Xbox 360 launch "
                      "(empty: the original one)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace {

constexpr uint32_t kTexture2D = 0x54583244;  // "TX2D"
constexpr uint32_t kDxt1 = 18;
constexpr uint32_t kDxt5 = 20;

uint32_t Read(const uint8_t* data) {
  uint32_t value;
  std::memcpy(&value, data, sizeof(value));
  return std::byteswap(value);
}

uint64_t Hash(const uint8_t* data, size_t size) {  // FNV-1a
  uint64_t hash = 0xCBF29CE484222325ull;
  for (size_t i = 0; i < size; ++i) {
    hash = (hash ^ data[i]) * 0x100000001B3ull;
  }
  return hash;
}

}  // namespace

// Start of sub_8275A320: r3 is the address of an "XPR2" resource container
// (offsets are from the end of its first 12 bytes):
//   header size, data size, count, count * {type, offset, size, name offset}.
void doa4_resources_loaded(PPCRegister& container) {
  if (REXCVAR_GET(stage_message).empty()) {
    return;
  }
  uint8_t* file = REX_KERNEL_MEMORY()->TranslateVirtual<uint8_t*>(container.u32);
  uint32_t header_size = Read(file + 4), data_size = Read(file + 8), count = Read(file + 12);
  if (header_size > 0x1000000 || uint64_t(count) * 16 + 4 > header_size) {
    return;
  }
  for (uint32_t i = 0; i < count; ++i) {
    const uint8_t* entry = file + 16 + i * 16;
    uint32_t offset = Read(entry + 4);
    if (Read(entry) != kTexture2D || uint64_t(offset) + 40 > header_size) {
      continue;
    }
    // The fetch constant follows the first 16 bytes of the texture object.
    const uint8_t* fetch = file + 12 + offset + 16;
    uint32_t base = Read(fetch + 4) & ~0xFFFu, format = Read(fetch + 4) & 0x3F;
    uint32_t size = Read(fetch + 8);
    for (const doa4::SignStyle* sign : {&doa4::kCasinoSign, &doa4::kRingSign}) {
      if (format != (sign->dxt5 ? kDxt5 : kDxt1) || (size & 0x1FFF) + 1 != uint32_t(sign->width) ||
          ((size >> 13) & 0x1FFF) + 1 != uint32_t(sign->height) ||
          uint64_t(base) + sign->memory_size() > data_size) {
        continue;
      }
      uint8_t* pixels = file + 12 + header_size + base;
      if (Hash(pixels, sign->memory_size()) == sign->original_hash) {
        doa4::DrawStageMessage(*sign, REXCVAR_GET(stage_message), pixels);
        REXLOG_INFO("doa4: custom message placed on the sign of the arena");
        return;
      }
    }
  }
}
