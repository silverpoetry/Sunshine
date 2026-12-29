/**
 * @file src/platform/windows/capture_policy.cpp
 * @brief Input desktop inspection and WGC fallback policy.
 */
#include "capture_policy.h"

#include "src/utility.h"

#include <array>
#include <utility>
#include <windows.h>

namespace platf::dxgi {
  input_desktop_e query_input_desktop() {
    const auto desktop = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!desktop) {
      return input_desktop_e::unavailable;
    }
    auto desktop_guard = util::fail_guard([desktop]() {
      CloseDesktop(desktop);
    });

    std::array<wchar_t, MAX_PATH> name {};
    if (!GetUserObjectInformationW(desktop, UOI_NAME, name.data(), sizeof(name), nullptr)) {
      return input_desktop_e::unavailable;
    }

    return _wcsicmp(name.data(), L"Default") == 0 ?
             input_desktop_e::default_desktop :
             input_desktop_e::other_desktop;
  }

  bool uses_wgc_desktop_fallback(std::string_view capture, bool enabled) {
    return enabled && capture == "wgc";
  }

  capture_backend_e capture_backend_for_desktop(input_desktop_e desktop) {
    // Only a confirmed return to the interactive desktop may restore WGC.
    return desktop == input_desktop_e::default_desktop ?
             capture_backend_e::wgc :
             capture_backend_e::duplication;
  }

  int hybrid_adapter_rank(std::string_view encoder, std::uint32_t vendor, std::uint64_t dedicated_memory, bool software) {
    if (software || (encoder == "nvenc" && vendor != 0x10de) ||
        (encoder == "quicksync" && vendor != 0x8086) || (encoder == "amdvce" && vendor != 0x1002)) {
      return -1;
    }
    // Follow automatic encoder preference, while leaving explicitly selected
    // vendors and adapter_name under the user's control.
    if (vendor == 0x10de) {
      return 3;
    }
    if (dedicated_memory >= 512ull * 1024 * 1024) {
      return 2;
    }
    return 1;
  }

  capture_switch_t::capture_switch_t(capture_backend_e backend, desktop_query_t query):
      backend_(backend),
      query_(std::move(query)) {
  }

  std::optional<capture_backend_e> capture_switch_t::poll(clock_t::time_point now, bool force) {
    if (!force && next_poll_ && now < *next_poll_) {
      return std::nullopt;
    }
    next_poll_ = now + poll_interval;

    const auto requested_backend = capture_backend_for_desktop(query_());
    if (requested_backend == backend_) {
      return std::nullopt;
    }
    return requested_backend;
  }
}  // namespace platf::dxgi
