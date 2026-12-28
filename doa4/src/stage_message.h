// doa4 - custom message for the signs of two arenas.

#pragma once

#include <cstdint>
#include <string_view>
#include <vector>

namespace doa4 {

// How the game draws its own message in a texture, and the texture itself.
struct SignStyle {
  int width;  // Multiple of 128, as the height in memory.
  int height;
  bool dxt5;  // DXT5 with the brightness in alpha, or DXT1 on black.
  float capital_height;
  float lowercase_scale;  // Lowercase letters as small capitals; 0 = as they are.
  int baseline;
  float start;  // Position of the text; negative = centered.
  float max_text_width;
  float letter_spacing;  // In capital heights.
  int led;  // Pixels between the LEDs; 0 = no LEDs.
  float glow_variance;
  float glow;
  uint64_t original_hash;  // FNV-1a of the game's texture.

  // The Xbox 360 stores textures in tiles of 128x128 pixels.
  size_t memory_size() const {
    return size_t(width) * ((height + 127) / 128 * 128) / (dxt5 ? 1 : 2);
  }
};

// Draws the message (UTF-8) like the game's own one, over the pixels of the
// texture, in the memory layout of the Xbox 360 (tiled, 16-bit big endian).
void DrawStageMessage(const SignStyle& style, std::string_view text, uint8_t* pixels);

// Paradise Hotel (stage_CP.tpr): a LED sign, "Congratulations on the Xbox 360
// Launch!".
inline constexpr SignStyle kCasinoSign = {
    2048, 128, true, 82.0f, 0.66f, 103, -1.0f, 1820.0f, 0.05f, 4, 12.0f, 0.75f, 0x537EC25A06A74C70ull};
// Wrestling ring (stage_PRO.tpr): the banner around the public and the screens,
// "Congratulations on the Xbox 360 Launch!!".
inline constexpr SignStyle kRingSign = {
    1024, 32, false, 16.0f, 0.0f, 24, 28.0f, 968.0f, 0.03f, 0, 5.0f, 0.95f, 0x377112CE59DD2494ull};

}  // namespace doa4
