/**
 * @file src/platform/windows/capture_policy.h
 * @brief Desktop-aware selection of Windows capture backends.
 */
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>

namespace platf::dxgi {
  /**
   * @brief Accessibility of the desktop currently receiving user input.
   */
  enum class input_desktop_e {
    default_desktop,  ///< The interactive desktop used by the WGC helper.
    other_desktop,  ///< Another desktop, including UAC and Winlogon desktops.
    unavailable,  ///< Windows could not provide the input desktop's identity.
  };

  /**
   * @brief Windows capture implementations supported by desktop fallback.
   */
  enum class capture_backend_e {
    duplication,  ///< DirectX Desktop Duplication.
    wgc,  ///< Windows.Graphics.Capture.
  };

  /**
   * @brief Inspect the input desktop without changing its state or permissions.
   * @return The input desktop's identity, or unavailable on an API failure.
   */
  input_desktop_e query_input_desktop();

  /**
   * @brief Determine whether the selected capture configuration enables fallback.
   * @param capture Configured capture method; an empty string means automatic.
   * @param enabled Whether WGC desktop fallback is enabled in settings.
   * @return True only for explicitly selected WGC with fallback enabled.
   */
  bool uses_wgc_desktop_fallback(std::string_view capture, bool enabled);

  /**
   * @brief Select the capture backend for an observed input desktop.
   * @param desktop Observed desktop identity.
   * @return WGC on the default desktop, otherwise Desktop Duplication.
   */
  capture_backend_e capture_backend_for_desktop(input_desktop_e desktop);

  /**
   * @brief Rank automatically selected encoding adapters independently of outputs.
   * @param encoder Requested encoder, or empty for automatic selection.
   * @param vendor PCI vendor ID reported by DXGI.
   * @param dedicated_memory Dedicated GPU memory in bytes.
   * @param software Whether DXGI identifies a software adapter.
   * @return Negative for incompatible adapters; larger ranks prefer discrete GPUs.
   */
  int hybrid_adapter_rank(std::string_view encoder, std::uint32_t vendor, std::uint64_t dedicated_memory, bool software);

  /**
   * @brief Request capture reinitialization when the input desktop changes backend.
   * @details The capture thread owns this monitor. Each replacement display gets a
   * new monitor, so backend selection never changes the user's saved configuration.
   */
  class capture_switch_t {
  public:
    using clock_t = std::chrono::steady_clock;  ///< Monotonic desktop polling clock.
    using desktop_query_t = std::function<input_desktop_e()>;  ///< Desktop query operation.

    static constexpr auto poll_interval = std::chrono::milliseconds(100);  ///< Maximum desktop query frequency.

    /**
     * @brief Monitor an initialized capture backend.
     * @param backend Backend owned by the current display.
     * @param query Desktop query, injectable for deterministic tests.
     */
    explicit capture_switch_t(capture_backend_e backend, desktop_query_t query = query_input_desktop);

    /**
     * @brief Check whether capture should be recreated with another backend.
     * @param now Current monotonic time.
     * @param force Bypass the polling interval after a capture failure.
     * @return Replacement backend when required, otherwise no value.
     */
    std::optional<capture_backend_e> poll(clock_t::time_point now, bool force = false);

  private:
    capture_backend_e backend_;  ///< Backend of the current display, unchanged until reinitialization.
    desktop_query_t query_;  ///< Input desktop inspection operation.
    std::optional<clock_t::time_point> next_poll_;  ///< Next allowed desktop inspection.
  };
}  // namespace platf::dxgi
