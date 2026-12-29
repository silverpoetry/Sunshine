/**
 * @file src/platform/windows/gpu_frame_bridge.h
 * @brief CPU staging transfer between capture and encoding D3D11 devices.
 */
#pragma once

#include <d3d11.h>
#include <winrt/base.h>

namespace platf::dxgi {
  /**
   * @brief Transfer a desktop texture without assuming cross-adapter sharing support.
   * @details Capture-thread owned. Textures are reused until dimensions, format or
   * devices change; UpdateSubresource consumes the mapped source row pitch.
   */
  class gpu_frame_bridge_t {
  public:
    /**
     * @brief Copy a single-sample desktop frame onto the encoder adapter.
     * @param source Frame owned by the display's capture adapter.
     * @param destination Encoding adapter's D3D11 device.
     * @param result AddRef'd destination texture, or null on failure.
     * @return HRESULT from texture creation, mapping or device removal checks.
     */
    HRESULT copy(ID3D11Texture2D *source, ID3D11Device *destination, ID3D11Texture2D **result);

  private:
    winrt::com_ptr<ID3D11Device> source_device_;  ///< Device owning the readback texture.
    winrt::com_ptr<ID3D11Device> destination_device_;  ///< Device owning the upload texture.
    winrt::com_ptr<ID3D11DeviceContext> source_context_;  ///< Capture-thread readback context.
    winrt::com_ptr<ID3D11DeviceContext> destination_context_;  ///< Capture-thread upload context.
    winrt::com_ptr<ID3D11Texture2D> staging_;  ///< Reusable CPU-readable source texture.
    winrt::com_ptr<ID3D11Texture2D> upload_;  ///< Reusable encoder-adapter texture.
    D3D11_TEXTURE2D_DESC description_ {};  ///< Geometry and format of cached resources.
  };
}  // namespace platf::dxgi
