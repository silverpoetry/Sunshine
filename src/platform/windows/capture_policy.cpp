/**
 * @file src/platform/windows/capture_policy.cpp
 * @brief Input desktop inspection and WGC fallback policy.
 */
#include <array>
#include <utility>

#include <windows.h>

#include "capture_policy.h"
#include "src/utility.h"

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
