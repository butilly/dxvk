#pragma once

#include <atomic>
#include <cstdint>
#include <iomanip>
#include "../util/util_env.h"
#include "../util/log/log.h"
#include "d3d11_context_state.h"

namespace dxvk::sd {
  inline bool enabled() {
    static const bool active = env::getExeName() == "sdhdship.exe";
    return active;
  }

  // The game's scene renderer and UI create shaders at different call sites.
  inline std::atomic<uint32_t> createdVs{0}, createdPs{0}, failed{0};
  inline std::atomic<uintptr_t> back{0};

  inline uintptr_t rva(uintptr_t caller) {
#ifdef _WIN32
    static const uintptr_t base = uintptr_t(GetModuleHandleW(nullptr));
    return caller - base;
#else
    return caller - 0x140000000ull;
#endif
  }

  inline void creation(bool vs, HRESULT hr, uintptr_t caller) {
    if (!enabled())
      return;
    if (FAILED(hr)) {
      if (failed.fetch_add(1) < 4)
        Logger::info(str::format("SDPass failure vs=", vs, " hr=", std::hex, uint32_t(hr), " caller=", caller));
      return;
    }
    if (rva(caller) == (vs ? 0xa1bd7du : 0xa1bd4du))
      (vs ? createdVs : createdPs).fetch_add(1);
  }

  // Only numerical identities are retained. No resource references or readbacks.
  struct Counts {
    uint32_t lists = 0, empty = 0, draws = 0, noVs = 0, depthOnly = 0;
    uint32_t sceneColor = 0, sceneDepth = 0;
    uint32_t sceneBinds = 0, color = 0, backDraws = 0, backCopies = 0, backClears = 0;
    uintptr_t firstMissing = 0, lastColor = 0, lastTarget = 0, lastSource = 0, lastBack = 0;

    void draw(const D3D11ContextState& s, uintptr_t caller) {
      ++draws;
      auto rt = s.om.rtvs[0].ptr();
      if (!s.vs) {
        if (!noVs++) firstMissing = caller;
        if (!rt && s.om.dsv) ++depthOnly;
        return;
      }
      auto offset = rva(caller);
      if (offset == 0xa22494 || offset == 0xa2252b) {
        if (rt && s.ps) ++sceneColor;
        if (!rt && s.om.dsv) ++sceneDepth;
      }
      if (rt && s.ps) {
        ++color;
        lastColor = caller;
        lastTarget = uintptr_t(rt->GetViewInfo().pResource);
        auto srv = s.srv[D3D11ShaderType::ePixel].views[0].ptr();
        lastSource = srv ? uintptr_t(srv->GetViewInfo().pResource) : 0;
        if (lastTarget == back.load(std::memory_order_relaxed)) {
          ++backDraws;
          lastBack = caller;
        }
      }
    }

    void merge(const Counts& c) {
      lists += c.lists + 1;
      empty += c.empty + (c.draws == 0);
      draws += c.draws;
      noVs += c.noVs;
      depthOnly += c.depthOnly;
      sceneBinds += c.sceneBinds;
      sceneColor += c.sceneColor;
      sceneDepth += c.sceneDepth;
      color += c.color;
      backDraws += c.backDraws;
      backCopies += c.backCopies;
      backClears += c.backClears;
      if (!firstMissing) firstMissing = c.firstMissing;
      if (c.lastColor) {
        lastColor = c.lastColor;
        lastTarget = c.lastTarget;
        lastSource = c.lastSource;
      }
      if (c.lastBack) lastBack = c.lastBack;
    }

    void report(uint32_t frame, const char* path) {
      Logger::info(str::format("SDPass frame=", frame, " path=", path,
        " lists=", lists, " noDrawLists=", empty, " draws=", draws,
        " noVS=", noVs, " noVSDepthOnly=", depthOnly, " sceneVSSet=", sceneBinds,
        " sceneColor=", sceneColor, " sceneDepth=", sceneDepth,
        " color=", color, " backDraws=", backDraws, " backCopies=", backCopies,
        " backClears=", backClears, " sceneCreatedVS=", createdVs.load(),
        " PS=", createdPs.load(), " failed=", failed.load(), std::hex,
        " missingAt=", firstMissing, " lastColorAt=", lastColor, " rt=", lastTarget,
        " srv0=", lastSource, " back=", back.load(), " backAt=", lastBack));
      *this = {};
    }
  };
}
