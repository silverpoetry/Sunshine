#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace platf::windows::cursor_image {
  /**
   * @brief Reconstruct a straight-alpha BGRA cursor image from two GDI renders.
   *
   * GDI does not consistently preserve the alpha channel when drawing cursors.
   * Rendering over black and white backgrounds makes the source alpha observable
   * from the RGB difference without relying on the DIB alpha bytes.
   *
   * @param black_bgra Cursor rendered over opaque black.
   * @param white_bgra Cursor rendered over opaque white.
   * @return Straight-alpha BGRA pixels, or an empty vector for invalid input.
   */
  std::vector<std::uint8_t> reconstruct_bgra(
    std::span<const std::uint8_t> black_bgra,
    std::span<const std::uint8_t> white_bgra
  );

  /**
   * @brief Reconstruct SDL-compatible monochrome cursor bit planes.
   *
   * The returned buffer contains the data plane followed by the mask plane.
   * Both planes are tightly packed, MSB first, with a row pitch of
   * `(width + 7) / 8`. This representation preserves transparent, black,
   * white, and screen-inverting cursor pixels.
   */
  std::vector<std::uint8_t> reconstruct_monochrome(
    std::span<const std::uint8_t> black_bgra,
    std::span<const std::uint8_t> white_bgra,
    std::uint16_t width,
    std::uint16_t height
  );
}
