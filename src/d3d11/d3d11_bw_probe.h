#pragma once

#include "../util/util_env.h"
#include <vector>

namespace dxvk {

  // One-shot, immediate-context comparisons. No image data leaves the process.
  class BwProbe {
    using Pixel = std::array<uint16_t, 4>;
    using Pixels = std::vector<Pixel>;
    ID3D11DeviceContext* ctx;
    const D3D11ContextState& state;
    const char* label = nullptr;
    Pixels before;
    bool resolve = false;

    Pixels read(const D3D11_VK_VIEW_INFO& view) const {
      if (view.Dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D
       || view.Image.MinLevel || view.Image.MinLayer || view.Image.NumLayers != 1)
        return {};

      auto src = static_cast<ID3D11Texture2D*>(view.pResource);
      D3D11_TEXTURE2D_DESC desc = {};
      src->GetDesc(&desc);
      if (desc.SampleDesc.Count != 1 || desc.Width < 16 || desc.Height < 16
       || (desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT
        && desc.Format != DXGI_FORMAT_R16G16B16A16_TYPELESS))
        return {};

      // Cover the center and lower lanes, capped at 2 MiB per copy.
      UINT width = std::min<UINT>(512, desc.Width);
      UINT height = std::min<UINT>(512, desc.Height);
      UINT x = (desc.Width - width) / 2;
      UINT y = desc.Height - height;
      D3D11_BOX box = { x, y, 0, x + width, y + height, 1 };
      desc.Width = width;
      desc.Height = height;
      desc.ArraySize = desc.MipLevels = 1;
      desc.Usage = D3D11_USAGE_STAGING;
      desc.BindFlags = desc.MiscFlags = 0;
      desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      Com<ID3D11Device> device;
      ctx->GetDevice(&device);
      Com<ID3D11Texture2D> copy;
      if (FAILED(device->CreateTexture2D(&desc, nullptr, &copy)))
        return {};

      Pixels pixels(width * height);
      ctx->CopySubresourceRegion(copy.ptr(), 0, 0, 0, 0, src, 0, &box);
      D3D11_MAPPED_SUBRESOURCE mapped = {};
      if (FAILED(ctx->Map(copy.ptr(), 0, D3D11_MAP_READ, 0, &mapped)))
        return {};
      for (UINT row = 0; row < height; row++)
        std::memcpy(pixels.data() + row * width,
          static_cast<const uint8_t*>(mapped.pData) + row * mapped.RowPitch, width * sizeof(Pixel));
      ctx->Unmap(copy.ptr(), 0);
      return pixels;
    }

    // Classify binary16 RGB without float conversion. Positive >= 1/1024
    // counts as lit. Report infinities and NaNs separately.
    static int classify(const Pixel& p) {
      bool lit = false;
      for (unsigned i = 0; i < 3; i++) {
        if ((p[i] & 0x7c00) == 0x7c00)
          return 2;
        lit |= p[i] >= 0x1400 && p[i] < 0x7c00;
      }
      return lit ? 1 : 0;
    }

  public:
    BwProbe(ID3D11DeviceContext* context, const D3D11ContextState& s)
    : ctx(context), state(s) {
      static const bool enabled = env::getExeBaseName() == "beatweaver";
      if (!enabled || !s.ps || !s.vs || !s.om.rtvs[0] || s.om.rtvs[2]
       || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
        return;

      static thread_local unsigned lanes = 0, ship = 0, blends = 0;
      if (lanes > 120 && ship > 120 && blends > 120)
        return;

      auto ps = s.ps->GetCommonShader();
      auto mask = ps->GetBindingMask();
      auto vs = s.vs->GetCommonShader()->GetName();
      unsigned n;
      if (vs == "vs.2992e8b68fc0068f84c51355ab1bcf40" && (mask.srvMask[0] & 1)) {
        n = ++lanes;
        if (n != 8 && n != 120) return;
        label = "lane";
      } else if (vs == "vs.206eb273d41d49de5323a3db36d9aa8b" && (mask.srvMask[0] & (1ull << 38))) {
        n = ++ship;
        if (n != 8 && n != 120) return;
        label = "ship";
      } else if (ps->GetName() == "fs.e3b615c137b786daeaa4f93d47b71b0f" && lanes && ship) {
        n = ++blends;
        if (n != 8 && n != 120) return;
        label = "resolve";
        resolve = true;
      } else {
        return;
      }

      D3D11_BLEND_DESC blend = {};
      if (s.om.cbState) s.om.cbState->GetDesc(&blend);
      const auto& rt = blend.RenderTarget[0];
      Logger::info(str::format("BW RGB ", label, " #", n, " ", ps->GetName(),
        " blend=", rt.BlendEnable, "/", unsigned(rt.SrcBlend), "/", unsigned(rt.DestBlend),
        "/", unsigned(rt.BlendOp)));
      if (!resolve)
        before = read(s.om.rtvs[0]->GetViewInfo());
    }

    ~BwProbe() {
      if (!label) return;

      // Read the background after the resolve to avoid inserting a barrier
      // between its producer and consumer on the frames under test.
      auto after = read(state.om.rtvs[0]->GetViewInfo());
      if (resolve) {
        const auto& bg = state.srv[D3D11ShaderType::ePixel].views[3];
        if (bg) before = read(bg->GetViewInfo());
      }
      if (before.empty() || before.size() != after.size()) {
        Logger::warn(str::format("BW RGB ", label, " unavailable ", before.size(), "/", after.size()));
        return;
      }

      unsigned counts[3][3] = {};
      unsigned changed = 0, alphaOnly = 0;
      for (size_t i = 0; i < before.size(); i++) {
        const auto& a = before[i];
        const auto& b = after[i];
        counts[classify(a)][classify(b)]++;
        if (a[0] != b[0] || a[1] != b[1] || a[2] != b[2]) changed++;
        else if (a[3] != b[3]) alphaOnly++;
      }
      Logger::info(str::format("BW RGB ", label, " pixels=", before.size(),
        " changed=", changed, " alphaOnly=", alphaOnly,
        " darkToLit=", counts[0][1], " litToDark=", counts[1][0],
        " keptLit=", counts[1][1], " invalidBefore=", counts[2][0]+counts[2][1]+counts[2][2],
        " invalidAfter=", counts[0][2]+counts[1][2]+counts[2][2]));
    }
  };
}
