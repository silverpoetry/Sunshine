/**
 * @file src/platform/windows/cursor_image.cpp
 * @brief Windows cursor image normalization.
 */

#include "cursor_image.h"

#include <algorithm>
#include <array>

namespace platf::windows::cursor_image {
  namespace {
    bool is_light_pixel(std::span<const std::uint8_t> bgra, std::size_t offset) {
      const int brightness = bgra[offset] + bgra[offset + 1] + bgra[offset + 2];
      return brightness >= 3 * 128;
    }

    void set_msb_bit(std::vector<std::uint8_t> &plane, std::size_t pitch, std::uint16_t x, std::uint16_t y) {
      plane[static_cast<std::size_t>(y) * pitch + x / 8] |= static_cast<std::uint8_t>(0x80u >> (x % 8));
    }
  }  // namespace

  std::vector<std::uint8_t> reconstruct_bgra(
    std::span<const std::uint8_t> black_bgra,
    std::span<const std::uint8_t> white_bgra
  ) {
    if (black_bgra.size() != white_bgra.size() || black_bgra.size() % 4 != 0) {
      return {};
    }

    std::vector<std::uint8_t> result(black_bgra.size());
    for (std::size_t offset = 0; offset < result.size(); offset += 4) {
      std::array<int, 3> background_contribution {};
      bool uses_xor = false;

      for (std::size_t channel = 0; channel < 3; ++channel) {
        const int black = black_bgra[offset + channel];
        const int white = white_bgra[offset + channel];
        uses_xor |= black > white + 1;
        background_contribution[channel] = std::max(0, white - black);
      }

      if (uses_xor) {
        // A legacy inverse cursor pixel cannot be represented with alpha. Use
        // its black-background result to produce a stable, visible cursor.
        std::copy_n(black_bgra.begin() + offset, 3, result.begin() + offset);
        result[offset + 3] = 0xFF;
        continue;
      }

      std::ranges::sort(background_contribution);
      const int alpha = 0xFF - background_contribution[1];
      result[offset + 3] = static_cast<std::uint8_t>(alpha);

      if (alpha == 0) {
        std::fill_n(result.begin() + offset, 3, 0);
        continue;
      }

      for (std::size_t channel = 0; channel < 3; ++channel) {
        const int premultiplied = black_bgra[offset + channel];
        const int straight = (premultiplied * 0xFF + alpha / 2) / alpha;
        result[offset + channel] = static_cast<std::uint8_t>(std::min(straight, 0xFF));
      }
    }

    return result;
  }

  std::vector<std::uint8_t> reconstruct_monochrome(
    std::span<const std::uint8_t> black_bgra,
    std::span<const std::uint8_t> white_bgra,
    std::uint16_t width,
    std::uint16_t height
  ) {
    const auto pixel_bytes = static_cast<std::size_t>(width) * height * 4;
    if (width == 0 || height == 0 || black_bgra.size() != pixel_bytes || white_bgra.size() != pixel_bytes) {
      return {};
    }

    const auto pitch = (static_cast<std::size_t>(width) + 7) / 8;
    const auto plane_size = pitch * height;
    std::vector<std::uint8_t> data_plane(plane_size);
    std::vector<std::uint8_t> mask_plane(plane_size);

    for (std::uint16_t y = 0; y < height; ++y) {
      for (std::uint16_t x = 0; x < width; ++x) {
        const auto offset = (static_cast<std::size_t>(y) * width + x) * 4;
        const bool light_on_black = is_light_pixel(black_bgra, offset);
        const bool light_on_white = is_light_pixel(white_bgra, offset);

        // SDL monochrome cursor truth table:
        // data=0 mask=0 transparent, data=1 mask=0 inverted,
        // data=0 mask=1 white,       data=1 mask=1 black.
        if (light_on_black != light_on_white) {
          if (light_on_black) {
            set_msb_bit(data_plane, pitch, x, y);
          }
        } else {
          set_msb_bit(mask_plane, pitch, x, y);
          if (!light_on_black) {
            set_msb_bit(data_plane, pitch, x, y);
          }
        }
      }
    }

    data_plane.insert(data_plane.end(), mask_plane.begin(), mask_plane.end());
    return data_plane;
  }
}
