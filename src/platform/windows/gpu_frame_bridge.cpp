/**
 * @file src/platform/windows/gpu_frame_bridge.cpp
 * @brief Readback and upload of desktop frames across independent GPU devices.
 */
#include "gpu_frame_bridge.h"

namespace platf::dxgi {
  HRESULT gpu_frame_bridge_t::copy(ID3D11Texture2D *source, ID3D11Device *destination, ID3D11Texture2D **result) {
    if (!result) {
      return E_INVALIDARG;
    }
    *result = nullptr;
    if (!source || !destination) {
      return E_INVALIDARG;
    }
    D3D11_TEXTURE2D_DESC desc {};
    source->GetDesc(&desc);
    if (desc.SampleDesc.Count != 1 || desc.ArraySize != 1 || desc.MipLevels != 1) {
      return E_INVALIDARG;
    }
    winrt::com_ptr<ID3D11Device> source_device;
    source->GetDevice(source_device.put());
    if (source_device_.get() != source_device.get() || destination_device_.get() != destination ||
        description_.Width != desc.Width || description_.Height != desc.Height || description_.Format != desc.Format ||
        !staging_ || !upload_) {
      staging_ = nullptr;
      upload_ = nullptr;
      source_context_ = nullptr;
      destination_context_ = nullptr;
      source_device_ = source_device;
      destination_device_.copy_from(destination);
      source_device_->GetImmediateContext(source_context_.put());
      destination->GetImmediateContext(destination_context_.put());
      description_ = desc;
      auto staging_desc = desc;
      staging_desc.Usage = D3D11_USAGE_STAGING;
      staging_desc.BindFlags = 0;
      staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      staging_desc.MiscFlags = 0;
      auto status = source_device_->CreateTexture2D(&staging_desc, nullptr, staging_.put());
      if (FAILED(status)) {
        return status;
      }
      auto upload_desc = desc;
      upload_desc.Usage = D3D11_USAGE_DEFAULT;
      upload_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
      upload_desc.CPUAccessFlags = 0;
      upload_desc.MiscFlags = 0;
      status = destination->CreateTexture2D(&upload_desc, nullptr, upload_.put());
      if (FAILED(status)) {
        return status;
      }
    }
    source_context_->CopyResource(staging_.get(), source);
    D3D11_MAPPED_SUBRESOURCE mapped {};
    const auto status = source_context_->Map(staging_.get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(status)) {
      return status;
    }
    destination_context_->UpdateSubresource(upload_.get(), 0, nullptr, mapped.pData, mapped.RowPitch, 0);
    source_context_->Unmap(staging_.get(), 0);
    const auto removed = destination->GetDeviceRemovedReason();
    if (FAILED(removed)) {
      return removed;
    }
    upload_.copy_to(result);
    return S_OK;
  }
}  // namespace platf::dxgi
