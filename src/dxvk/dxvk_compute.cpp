#include "../util/thread.h"
#include <cstring>
#include <iomanip>
#include <sstream>

#include "../util/util_env.h"
#include "../util/util_time.h"

#include "dxvk_compute.h"
#include "dxvk_device.h"
#include "dxvk_graphics.h"
#include "dxvk_pipemanager.h"

namespace dxvk {
  
  DxvkComputePipeline::DxvkComputePipeline(
          DxvkDevice*                 device,
          DxvkPipelineManager*        pipeMgr,
          DxvkComputePipelineShaders  shaders,
          DxvkShaderPipelineLibrary*  library)
  : m_device        (device),
    m_stats         (&pipeMgr->m_stats),
    m_library       (library),
    m_shaders       (std::move(shaders)),
    m_layout        (device, pipeMgr, m_shaders.cs->getLayout()),
    m_debugName     (createDebugName()) {

  }
  
  
  DxvkComputePipeline::~DxvkComputePipeline() {
    m_library->releasePipelineHandle();

    m_pipelines.forEach([this] (const DxvkComputePipelineInstance& instance) {
      this->destroyPipeline(instance.handle);
    });
  }
  
  
  VkPipeline DxvkComputePipeline::getPipelineHandle(
    const DxvkComputePipelineStateInfo& state) {
    if (!m_libraryHandle) {
      // Retrieve actual pipeline handle on first use. This
      // may wait for an ongoing compile job to finish, or
      // compile the pipeline immediately on the calling thread.
      m_libraryHandle = m_library->acquirePipelineHandle().handle;
    }

    if (*m_libraryHandle) {
      // Compute pipelines without spec constants are always
      // pre-compiled, so we'll almost always hit this path
      return *m_libraryHandle;
    } else {
      // Slow path for compute shaders that do use spec constants
      DxvkComputePipelineInstance* instance = this->findInstance(state);

      if (unlikely(!instance)) {
        std::lock_guard<dxvk::mutex> lock(m_mutex);
        instance = this->findInstance(state);

        if (!instance)
          instance = this->createInstance(state);
      }

      return instance->handle;
    }
  }


  void DxvkComputePipeline::compilePipeline(
    const DxvkComputePipelineStateInfo& state) {
    if (!m_library) {
      std::lock_guard<dxvk::mutex> lock(m_mutex);

      if (!this->findInstance(state))
        this->createInstance(state);
    }
  }
  
  
  DxvkComputePipelineInstance* DxvkComputePipeline::createInstance(
    const DxvkComputePipelineStateInfo& state) {
    VkPipeline newPipelineHandle = this->createPipeline(state);

    m_stats->numComputePipelines += 1;
    return m_pipelines.add(state, newPipelineHandle);
  }

  
  DxvkComputePipelineInstance* DxvkComputePipeline::findInstance(
    const DxvkComputePipelineStateInfo& state) {
    return m_pipelines.find(state);
  }
  
  
  // Some compilers take a different path for LocalSizeId even when all
  // three dimensions are ordinary constants. Preserve their exact values.
  static bool useLiteralLocalSize(SpirvCodeBuffer& code) {
    for (auto mode : code) {
      if (mode.opCode() != spv::OpExecutionModeId || mode.length() != 6
       || mode.arg(2) != spv::ExecutionModeLocalSizeId)
        continue;

      uint32_t dims[3] = {};
      for (auto constant : code) {
        if (constant.opCode() != spv::OpConstant || constant.length() != 4)
          continue;
        for (uint32_t i = 0; i < 3; i++) {
          if (mode.arg(3 + i) == constant.arg(2))
            dims[i] = constant.arg(3);
        }
      }
      if (!dims[0] || !dims[1] || !dims[2])
        return false;

      mode.setArg(0, (6u << spv::WordCountShift) | spv::OpExecutionMode);
      mode.setArg(2, spv::ExecutionModeLocalSize);
      for (uint32_t i = 0; i < 3; i++)
        mode.setArg(3 + i, dims[i]);
      return true;
    }
    return false;
  }

  // This shader only addresses descriptor-backed buffers. Check the final
  // module, since layout fixups can introduce physical buffer pointers.
  static bool useLogicalAddressing(SpirvCodeBuffer& code) {
    uint32_t capability = 0;
    uint32_t model = 0;
    for (auto op : code) {
      if ((op.opCode() == spv::OpTypePointer && op.arg(2) == spv::StorageClassPhysicalStorageBuffer)
       || (op.opCode() == spv::OpTypeForwardPointer && op.arg(2) == spv::StorageClassPhysicalStorageBuffer))
        return false;

      if (op.opCode() == spv::OpCapability && op.arg(1) == spv::CapabilityPhysicalStorageBufferAddresses)
        capability = op.offset();
      if (op.opCode() == spv::OpMemoryModel && op.arg(1) == spv::AddressingModelPhysicalStorageBuffer64)
        model = op.offset();
    }
    if (!capability || !model)
      return false;

    code.data()[model + 1] = spv::AddressingModelLogical;
    code.beginInsertion(capability);
    code.erase(2);
    code.endInsertion();
    return true;
  }

  VkPipeline DxvkComputePipeline::createPipeline(
    const DxvkComputePipelineStateInfo& state) const {
    auto vk = m_device->vkd();
    auto layout = m_layout.getLayout(DxvkPipelineLayoutType::Merged);

    DxvkPipelineSpecConstantState scState(m_shaders.cs->metadata().specConstantMask, state.sc);
    
    DxvkShaderStageInfo stageInfo(m_device, layout);
    auto code = m_shaders.cs->getCode(m_layout.getBindingMap(DxvkPipelineLayoutType::Merged), nullptr);
    bool target = m_shaders.cs->debugName() == "cs.dc7f676e3aecffe80400e61bf8a09e06"
               && env::getExeName() == "DropDuchy-Win64-Shipping.exe";
    const VkSpecializationInfo* specInfo = &scState.scInfo;
    if (target) {
      Logger::info(str::format("Compute logical addressing applied: ", useLogicalAddressing(code)));
      Logger::info(str::format("Compute literal local size applied: ", useLiteralLocalSize(code)));
      // The layout may reserve specialization slots unused by the final module.
      bool hasSpecId = false;
      uint32_t loopsMarked = 0;
      for (auto op : code) {
        if (op.opCode() == spv::OpLoopMerge && op.length() == 4 && !op.arg(3)) {
          op.setArg(3, spv::LoopControlDontUnrollMask);
          loopsMarked++;
        }
        if (op.opCode() == spv::OpDecorate && op.length() >= 4 && op.arg(2) == spv::DecorationSpecId) {
          hasSpecId = true;
        }
      }
      Logger::info(str::format("Compute DontUnroll loops marked: ", loopsMarked));
      if (!hasSpecId) {
        Logger::info(str::format("Compute omitted unused specialization map: ", specInfo->mapEntryCount, " entries"));
        specInfo = nullptr;
      }
    }
    stageInfo.addStage(VK_SHADER_STAGE_COMPUTE_BIT, std::move(code), specInfo);

    VkPipelineCreateFlags2CreateInfo flags = { VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO };

    if (m_device->canUseDescriptorHeap())
      flags.flags |= VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT;

    if (m_device->canUseDescriptorBuffer())
      flags.flags |= VK_PIPELINE_CREATE_2_DESCRIPTOR_BUFFER_BIT_EXT;

    VkComputePipelineCreateInfo info = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    info.stage                = *stageInfo.getStageInfos();
    info.layout               = layout->getPipelineLayout();
    info.basePipelineIndex    = -1;

    // Request a cheaper driver compile for the specialized pipeline that stalls.
    if (target) {
      if (flags.flags)
        flags.flags |= VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT;
      else
        info.flags |= VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT;
    }

    if (flags.flags)
      flags.pNext = std::exchange(info.pNext, &flags);

    // Exercise the named-module driver path without changing the shader or
    // specialization data. Leave stages with extra mapping metadata alone.
    VkShaderModule module = VK_NULL_HANDLE;
    if (target && !m_device->canUseDescriptorHeap()) {
      const auto* moduleInfo = static_cast<const VkShaderModuleCreateInfo*>(info.stage.pNext);
      if (moduleInfo && moduleInfo->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO
       && !moduleInfo->pNext) {
        Logger::info("Compute explicit shader module begin");
        VkResult result = vk->vkCreateShaderModule(vk->device(), moduleInfo, nullptr, &module);
        Logger::info(str::format("Compute explicit shader module end: ", result));
        if (result == VK_SUCCESS) {
          info.stage.module = module;
          info.stage.pNext = nullptr;
        } else
          module = VK_NULL_HANDLE;
      }
    }
    VkPipeline pipeline = VK_NULL_HANDLE;
    const auto trace = str::format("specialized shader=", m_shaders.cs->debugName(), " thread=", dxvk::this_thread::get_id());
    Logger::info(str::format("Compute pipeline begin: ", trace));
    VkResult vr = vk->vkCreateComputePipelines(vk->device(),
          VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
    Logger::info(str::format("Compute pipeline end: ", trace, " result=", vr));

    if (module)
      vk->vkDestroyShaderModule(vk->device(), module, nullptr);

    if (vr != VK_SUCCESS) {
      Logger::err(str::format("DxvkComputePipeline: Failed to compile pipeline: ", vr));
      this->logPipelineState(LogLevel::Error, state);
      return VK_NULL_HANDLE;
    }

    return pipeline;
  }


  void DxvkComputePipeline::destroyPipeline(VkPipeline pipeline) {
    auto vk = m_device->vkd();

    vk->vkDestroyPipeline(vk->device(), pipeline, nullptr);
  }
  
  
  void DxvkComputePipeline::logPipelineState(
          LogLevel                      level,
    const DxvkComputePipelineStateInfo& state) const {
    std::stringstream sstr;
    sstr << "  cs  : " << m_shaders.cs->debugName() << std::endl;

    bool hasSpecConstants = false;

    for (uint32_t i = 0; i < MaxNumSpecConstants; i++) {
      if (state.sc.specConstants[i]) {
        if (!hasSpecConstants) {
          sstr << "Specialization constants:" << std::endl;
          hasSpecConstants = true;
        }

        sstr << "  " << i << ": 0x" << std::hex << std::setw(8) << std::setfill('0') << state.sc.specConstants[i] << std::dec << std::endl;
      }
    }

    Logger::log(level, sstr.str());
  }


  std::string DxvkComputePipeline::createDebugName() const {
    std::string shaderName = m_shaders.cs->debugName();
    size_t len = std::min(shaderName.size(), size_t(10));

    return str::format("[", shaderName.substr(0, len), "]");
  }

}
