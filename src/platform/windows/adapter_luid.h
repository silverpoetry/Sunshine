/**
 * @file src/platform/windows/adapter_luid.h
 * @brief Exact adapter selection shared with the WGC user-session helper.
 */
#pragma once

#include <dxgi1_2.h>
#include <winrt/base.h>

namespace platf::dxgi {
  /**
   * @brief Resolve the parent's adapter identity without consulting GPU preferences.
   * @param factory Factory used to enumerate hardware adapters in this process.
   * @param luid Exact parent-selected adapter identifier.
   * @return Matching adapter, or null when no adapter has that LUID.
   */
  inline winrt::com_ptr<IDXGIAdapter1> find_adapter_by_luid(IDXGIFactory1 *factory, const LUID &luid) {
    if (!factory) {
      return {};
    }
    for (UINT index = 0;; ++index) {
      winrt::com_ptr<IDXGIAdapter1> adapter;
      if (FAILED(factory->EnumAdapters1(index, adapter.put()))) {
        return {};
      }
      DXGI_ADAPTER_DESC1 desc {};
      if (SUCCEEDED(adapter->GetDesc1(&desc)) &&
          desc.AdapterLuid.HighPart == luid.HighPart && desc.AdapterLuid.LowPart == luid.LowPart) {
        return adapter;
      }
    }
  }
}  // namespace platf::dxgi
