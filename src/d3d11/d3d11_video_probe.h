#pragma once

#include <atomic>
#include "../util/util_env.h"

namespace dxvk::videoProbe {
  inline std::atomic_uint blits{0};

  inline bool enabled() {
    static const bool active = env::getExeName() == "Age of Barbarians Chronicles.exe";
    return active;
  }

  inline bool sample(UINT n) {
    return n == 1 || n == 30 || n == 180 || n == 480 || n == 900 || n == 1500;
  }

  // Only report aggregate brightness and alpha, never pixel data.
  inline void inspect(ID3D11DeviceContext* ctx, ID3D11Resource* resource,
                      const char* stage, UINT n) {
    Com<ID3D11Texture2D> texture;
    if (FAILED(resource->QueryInterface(__uuidof(ID3D11Texture2D),
          reinterpret_cast<void**>(&texture)))) {
      Logger::warn(str::format("VideoProbe ", stage, " no texture"));
      return;
    }

    D3D11_TEXTURE2D_DESC desc;
    texture->GetDesc(&desc);
    auto tag = str::format("VideoProbe ", stage, " #", n, " blits=", blits.load(),
      " ", desc.Width, "x", desc.Height, " fmt=", UINT(desc.Format));
    bool planar = desc.Format == DXGI_FORMAT_NV12;
    if (desc.SampleDesc.Count != 1 || desc.ArraySize != 1 || desc.MipLevels != 1
     || (!planar && desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM
                 && desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM
                 && desc.Format != DXGI_FORMAT_B8G8R8X8_UNORM
                 && desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
                 && desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)) {
      Logger::warn(tag + " unsupported layout");
      return;
    }

    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    Com<ID3D11Device> device;
    ctx->GetDevice(&device);
    Com<ID3D11Texture2D> staging;
    HRESULT hr = device->CreateTexture2D(&desc, nullptr, &staging);
    if (FAILED(hr)) {
      Logger::warn(str::format(tag, " staging failed ", hr));
      return;
    }

    ctx->CopyResource(staging.ptr(), texture.ptr());
    D3D11_MAPPED_SUBRESOURCE map = {};
    hr = ctx->Map(staging.ptr(), 0, D3D11_MAP_READ, 0, &map);
    if (FAILED(hr)) {
      Logger::warn(str::format(tag, " map failed ", hr));
      return;
    }

    UINT low = 255, high = 0, lit = 0, opaque = 0;
    for (UINT y = 0; y < 36; y++) {
      auto row = static_cast<const BYTE*>(map.pData) + ((2*y+1)*desc.Height/72) * map.RowPitch;
      for (UINT x = 0; x < 64; x++) {
        UINT col = (2*x+1)*desc.Width/128;
        UINT value = planar ? row[col] :
          (row[4*col] + row[4*col+1] + row[4*col+2]) / 3u;
        if (value < low) low = value;
        if (value > high) high = value;
        lit += value > (planar ? 24u : 8u);
        opaque += !planar && row[4*col+3] == 255;
      }
    }
    ctx->Unmap(staging.ptr(), 0);
    Logger::info(str::format(tag, " range=", low, "..", high,
      " lit=", lit, "/2304 opaque=", opaque));
  }
}
