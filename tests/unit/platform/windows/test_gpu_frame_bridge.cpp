/**
 * @file tests/unit/platform/windows/test_gpu_frame_bridge.cpp
 * @brief Exercise cross-device texture transfers using two real D3D11 WARP devices.
 */
#ifdef _WIN32
  #include "src/platform/windows/adapter_luid.h"
  #include "src/platform/windows/gpu_frame_bridge.h"
  #include "src/platform/windows/wgc_helper_ipc.h"

  #include <array>
  #include <cstring>
  #include <gtest/gtest.h>
  #include <vector>

namespace {
  /**
   * @brief Two independent devices model capture and encoder resource ownership.
   */
  class GpuFrameBridgeTest: public testing::Test {
  protected:
    winrt::com_ptr<ID3D11Device> capture;  ///< Source device.
    winrt::com_ptr<ID3D11Device> encoder;  ///< Destination device.
    winrt::com_ptr<ID3D11DeviceContext> capture_context;  ///< Source upload context.
    winrt::com_ptr<ID3D11DeviceContext> encoder_context;  ///< Destination readback context.
    platf::dxgi::gpu_frame_bridge_t bridge;  ///< Transfer object reused across frames.

    /** @brief Create actual D3D11 devices without requiring particular hardware. */
    void SetUp() override {
      ASSERT_EQ(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, capture.put(), nullptr, capture_context.put()), S_OK);
      ASSERT_EQ(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, encoder.put(), nullptr, encoder_context.put()), S_OK);
    }

    /**
     * @brief Verify every row after transfer, including padded rows and resource changes.
     * @param width Width deliberately chosen to require row-pitch padding.
     * @param format SDR or HDR pixel format.
     * @param pixel_bytes Bytes per pixel for the specified format.
     * @param seed Pixel pattern seed to detect stale frames.
     * @param height Frame height, including a full-resolution hardware regression case.
     */
    void verify_frame(UINT width, DXGI_FORMAT format, UINT pixel_bytes, unsigned seed, UINT height = 13) {
      const UINT row_bytes = width * pixel_bytes;
      std::vector<unsigned char> pixels(row_bytes * height);
      for (std::size_t index = 0; index < pixels.size(); ++index) {
        pixels[index] = static_cast<unsigned char>(index * 17 + seed);
      }
      if (format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        // Finite half-floats model HDR desktop pixels. Arbitrary byte patterns
        // include signaling NaNs, which hardware drivers may canonicalize.
        for (std::size_t index = 0; index < pixels.size() / 2; ++index) {
          const std::uint16_t half = static_cast<std::uint16_t>(0x3400 + (index * 17 + seed) % 0x800);
          std::memcpy(pixels.data() + index * 2, &half, sizeof(half));
        }
      }
      D3D11_TEXTURE2D_DESC desc {};
      desc.Width = width;
      desc.Height = height;
      desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
      desc.Format = format;
      desc.Usage = D3D11_USAGE_DEFAULT;
      winrt::com_ptr<ID3D11Texture2D> source;
      D3D11_SUBRESOURCE_DATA initial {pixels.data(), row_bytes, 0};
      ASSERT_EQ(capture->CreateTexture2D(&desc, &initial, source.put()), S_OK);
      winrt::com_ptr<ID3D11Texture2D> result;
      ASSERT_EQ(bridge.copy(source.get(), encoder.get(), result.put()), S_OK);
      winrt::com_ptr<ID3D11Device> result_device;
      result->GetDevice(result_device.put());
      EXPECT_EQ(result_device.get(), encoder.get());
      desc.Usage = D3D11_USAGE_STAGING;
      desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      winrt::com_ptr<ID3D11Texture2D> readback;
      ASSERT_EQ(encoder->CreateTexture2D(&desc, nullptr, readback.put()), S_OK);
      encoder_context->CopyResource(readback.get(), result.get());
      D3D11_MAPPED_SUBRESOURCE mapped {};
      ASSERT_EQ(encoder_context->Map(readback.get(), 0, D3D11_MAP_READ, 0, &mapped), S_OK);
      for (UINT row = 0; row < height; ++row) {
        EXPECT_EQ(std::memcmp(static_cast<unsigned char *>(mapped.pData) + row * mapped.RowPitch, pixels.data() + row * row_bytes, row_bytes), 0) << "row " << row << " format " << format;
      }
      encoder_context->Unmap(readback.get(), 0);
    }
  };
}  // namespace

TEST_F(GpuFrameBridgeTest, PreservesSdrPixelsAndRowPitchAcrossRepeatedFrames) {
  verify_frame(127, DXGI_FORMAT_B8G8R8A8_UNORM, 4, 3);
  verify_frame(127, DXGI_FORMAT_B8G8R8A8_UNORM, 4, 199);
}

TEST_F(GpuFrameBridgeTest, RebuildsTexturesWhenResolutionOrHdrFormatChanges) {
  verify_frame(127, DXGI_FORMAT_B8G8R8A8_UNORM, 4, 7);
  verify_frame(193, DXGI_FORMAT_B8G8R8A8_UNORM, 4, 13);
  verify_frame(193, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, 21);
  verify_frame(63, DXGI_FORMAT_B8G8R8A8_UNORM, 4, 37);
}

TEST_F(GpuFrameBridgeTest, RejectsInvalidArgumentsWithoutReturningAnOldTexture) {
  winrt::com_ptr<ID3D11Texture2D> result;
  EXPECT_EQ(bridge.copy(nullptr, encoder.get(), result.put()), E_INVALIDARG);
  EXPECT_FALSE(result);
  EXPECT_EQ(bridge.copy(nullptr, nullptr, nullptr), E_INVALIDARG);
  D3D11_TEXTURE2D_DESC desc {};
  desc.Width = desc.Height = 32;
  desc.MipLevels = 2;
  desc.ArraySize = desc.SampleDesc.Count = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  winrt::com_ptr<ID3D11Texture2D> source;
  ASSERT_EQ(capture->CreateTexture2D(&desc, nullptr, source.put()), S_OK);
  EXPECT_EQ(bridge.copy(source.get(), encoder.get(), result.put()), E_INVALIDARG);
}

TEST_F(GpuFrameBridgeTest, TransfersBetweenPhysicalAdaptersWhenTwoAreAvailable) {
  winrt::com_ptr<IDXGIFactory1> factory;
  ASSERT_EQ(CreateDXGIFactory1(IID_IDXGIFactory1, factory.put_void()), S_OK);
  std::vector<winrt::com_ptr<ID3D11Device>> devices;
  for (UINT index = 0;; ++index) {
    winrt::com_ptr<IDXGIAdapter1> adapter;
    if (FAILED(factory->EnumAdapters1(index, adapter.put()))) {
      break;
    }
    DXGI_ADAPTER_DESC1 desc {};
    if (FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
      continue;
    }
    winrt::com_ptr<ID3D11Device> device;
    if (SUCCEEDED(D3D11CreateDevice(adapter.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, nullptr))) {
      devices.emplace_back(std::move(device));
    }
  }
  if (devices.size() < 2) {
    GTEST_SKIP() << "Two physical GPUs are required for this additional hardware transfer test";
  }
  capture_context = nullptr;
  encoder_context = nullptr;
  capture = devices[0];
  encoder = devices[1];
  capture->GetImmediateContext(capture_context.put());
  encoder->GetImmediateContext(encoder_context.put());
  verify_frame(127, DXGI_FORMAT_B8G8R8A8_UNORM, 4, 41);
  verify_frame(193, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, 57);
  // Exercise both directions, including the integrated-to-discrete path used
  // by laptop secure-desktop capture, and invalidate the bridge's device cache.
  capture_context = nullptr;
  encoder_context = nullptr;
  std::swap(capture, encoder);
  capture->GetImmediateContext(capture_context.put());
  encoder->GetImmediateContext(encoder_context.put());
  verify_frame(2560, DXGI_FORMAT_B8G8R8A8_UNORM, 4, 73, 1440);
  verify_frame(193, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, 91);
}

TEST(WgcAdapterSelectionTest, ResolvesEveryExactLuidAndNeverFallsBackToDefault) {
  using platf::dxgi::find_adapter_by_luid;
  winrt::com_ptr<IDXGIFactory1> factory;
  ASSERT_EQ(CreateDXGIFactory1(IID_IDXGIFactory1, factory.put_void()), S_OK);
  for (UINT index = 0;; ++index) {
    winrt::com_ptr<IDXGIAdapter1> adapter;
    if (FAILED(factory->EnumAdapters1(index, adapter.put()))) {
      break;
    }
    DXGI_ADAPTER_DESC1 requested {};
    ASSERT_EQ(adapter->GetDesc1(&requested), S_OK);
    auto selected = find_adapter_by_luid(factory.get(), requested.AdapterLuid);
    ASSERT_TRUE(selected);
    DXGI_ADAPTER_DESC1 actual {};
    ASSERT_EQ(selected->GetDesc1(&actual), S_OK);
    EXPECT_EQ(actual.AdapterLuid.HighPart, requested.AdapterLuid.HighPart);
    EXPECT_EQ(actual.AdapterLuid.LowPart, requested.AdapterLuid.LowPart);
  }
  EXPECT_FALSE(find_adapter_by_luid(factory.get(), LUID {0xffffffff, -1}));
  EXPECT_FALSE(find_adapter_by_luid(nullptr, LUID {}));
}

TEST(WgcHelperProtocolTest, InitializationCarriesTheExactAdapterAndRejectsOlderHelpers) {
  namespace ipc = platf::dxgi::wgc_helper;
  ipc::init_message message {};
  message.header = ipc::make_header(ipc::message_type::init, sizeof(message));
  message.adapter_luid = {0x12345678, -42};
  std::array<unsigned char, sizeof(message)> wire {};
  std::memcpy(wire.data(), &message, sizeof(message));
  ipc::init_message received {};
  std::memcpy(&received, wire.data(), sizeof(received));
  EXPECT_TRUE(ipc::valid_header(received.header, ipc::message_type::init, sizeof(received)));
  EXPECT_EQ(received.adapter_luid.LowPart, 0x12345678u);
  EXPECT_EQ(received.adapter_luid.HighPart, -42);
  received.header.version = 1;
  EXPECT_FALSE(ipc::valid_header(received.header, ipc::message_type::init, sizeof(received)));
}
#endif
