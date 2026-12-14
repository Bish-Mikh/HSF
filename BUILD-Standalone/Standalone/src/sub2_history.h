#pragma once

#include "hook_patch.h"
#include "sub2_completion.h"
#include <windows.h>
#include <array>
#include <atomic>
#include <cstring>
#include <cstdio>
#include <mutex>
#include <string_view>

namespace hsf::sub2 {

void RegisterPresentIdentity();
void UnregisterPresentIdentity();
bool CapturePresentIdentity();
void MarkRealPresent(uint64_t start,uint64_t end);

struct Counts {
  uint64_t epoch = 0, real = 0, generated = 0, reconstructed = 0, phase_changes = 0, rejected = 0;
  bool active = false;
  uint64_t planned = 0, missing_real = 0, missing_generated = 0;
  uint64_t real_first = 0, late_generated = 0, duplicate = 0, submit_failed = 0, expired_reconstructed = 0;
};

struct SubmissionCounts {
  void* owner = nullptr;
  uint64_t real = 0, generated = 0;
};

struct AnnounceTelemetry {
  uint64_t total = 0;
  uint64_t clamped = 0;
  uint32_t last_target = 0;
  uint8_t last_orig_max = 0;
  uint8_t last_sent_max = 0;
  uint8_t last_slots = 0;
};

namespace detail {
inline std::atomic<bool> dfg_clamp_max_one{false};
inline std::atomic<uint64_t> announce_total{0}, announce_clamped{0};
inline std::atomic<uint32_t> announce_last_target{0};
inline std::atomic<uint8_t> announce_last_orig_max{0}, announce_last_sent_max{0}, announce_last_slots{0};
inline SubmissionCounts output_counts;
inline std::atomic<const uint8_t*> async_options_primary{}, async_options_secondary{};
using VsyncDecision = uint8_t (*)(const uint8_t*);
inline VsyncDecision vsync_decision = nullptr;

inline uint8_t NativeVsyncDecision(const uint8_t* options) {
  if (options && (options==async_options_primary.load(std::memory_order_relaxed) ||
                  options==async_options_secondary.load(std::memory_order_relaxed))) {
    // Use the native asynchronous present mode's VSync classification.
    // Preserve the profile and the original classifier for other contexts.
    std::array<uint8_t,12> native_options;
    std::memcpy(native_options.data(),options,native_options.size());
    native_options[9]=1;
    return vsync_decision(native_options.data());
  }
  return vsync_decision(options);
}
using Process = void (*)(void*,uint32_t,uint64_t,uint8_t*);
using Launch = void (*)(void*,uint32_t,uint8_t*,uint8_t,uint8_t);
using SetPacer = uint64_t (*)(void*,uint32_t,uint8_t,uint64_t);
using Enqueue = void (*)(void*,uint64_t,uint64_t,uint32_t,uint8_t);
using Present = uint64_t (*)(void*,uint64_t,const uint8_t*,void*,void*);
using Submit = HRESULT (*)(void*,void*,void*,const uint8_t*,uint32_t,void*);
using Dispatch = int (*)(const uint8_t*,void*,void*,uint32_t,uint32_t,uint32_t);

struct Plan {
  void* owner = nullptr;
  uint64_t id = 0, epoch = 0;
  float phase = .5f;
  bool skip = false, phase_seen = false, reconstructed = false;
  CompletionPair completion;
};

inline std::mutex lock, install_lock;
inline std::array<Plan,128> plans;
inline Counts counts;
inline std::atomic<bool> ready{false};
inline hookpatch::HookSet hooks;
inline Process process = nullptr;
inline Launch launch = nullptr;
inline SetPacer set_pacer = nullptr;
inline Enqueue enqueue = nullptr;
inline Present present = nullptr;
inline Submit submit = nullptr;
inline Dispatch dispatch[2]{};
inline HMODULE dispatch_modules[2]{};

struct Worker {
  void* owner = nullptr;
  uint64_t id = 0;
  uint8_t* packet = nullptr;
  bool planned = false, skip = false, suppress = false;
};
inline thread_local Worker worker;
inline thread_local bool announce_skip = false;
struct Submission {
  void* owner = nullptr;
  uint64_t id = 0;
};
inline thread_local Submission submission;

template<class T> T Load(const void* data, size_t offset) {
  T result;
  std::memcpy(&result,static_cast<const uint8_t*>(data)+offset,sizeof(result));
  return result;
}

inline Plan* Find(void* owner,uint64_t id) {
  auto& plan = plans[id%plans.size()];
  return plan.owner==owner && plan.id==id && !plan.completion.Complete(plan.skip) ? &plan : nullptr;
}

inline void Reject(const Plan& plan) {
  if (plan.epoch==counts.epoch) ++counts.rejected;
}

inline bool HasBothDescriptors(const uint8_t* packet) {
  return packet && Load<uint32_t>(packet,4)==1 && Load<uint32_t>(packet,8)==2 &&
      packet[0x58+0xb8]!=0 && packet[0x58+0xc0+0xb8]==0;
}

inline void ProcessFrame(void* owner,uint32_t state,uint64_t id,uint8_t* packet) {
  if (!ready) { process(owner,state,id,packet); return; }
  const auto previous = worker;
  {
    const std::lock_guard guard(lock);
    const auto* plan = Find(owner,id);
    worker = {owner,id,packet,plan!=nullptr,plan && plan->skip,false};
  }
  process(owner,state,id,packet);
  worker = previous;
}

inline uint64_t Announce(void* owner,uint32_t timing,uint8_t maximum,uint64_t slots) {
  if (announce_skip && slots==2) {
    slots=1;
    announce_skip=false;
  }
  const uint8_t orig_max = maximum;
  uint8_t sent_max = maximum;
  if (dfg_clamp_max_one.load(std::memory_order_relaxed) && timing > 0 && maximum > 1) {
    sent_max = 1;
    announce_clamped.fetch_add(1, std::memory_order_relaxed);
  }
  announce_total.fetch_add(1, std::memory_order_relaxed);
  announce_last_target.store(timing, std::memory_order_relaxed);
  announce_last_orig_max.store(orig_max, std::memory_order_relaxed);
  announce_last_sent_max.store(sent_max, std::memory_order_relaxed);
  announce_last_slots.store(static_cast<uint8_t>(slots & 0xFFu), std::memory_order_relaxed);
  return set_pacer(owner,timing,sent_max,slots);
}

inline void EnqueuePresent(void* owner,uint64_t id,uint64_t fence,uint32_t slots,uint8_t flags) {
  if (worker.skip && worker.id==id && slots==2) slots=1;
  enqueue(owner,id,fence,slots,flags);
}

inline void LaunchPresent(void* owner,uint32_t index,uint8_t* packet,uint8_t also_real,uint8_t first) {
  if (!worker.skip || index!=0 || !also_real || !HasBothDescriptors(packet)) {
    if (worker.skip) {
      const std::lock_guard guard(lock);
      if (const auto* item=Find(worker.owner,worker.id)) Reject(*item);
    }
    launch(owner,index,packet,also_real,first);
    return;
  }
  auto* descriptor=packet+0x58;
  std::array<uint8_t,0xc0> saved;
  std::memcpy(saved.data(),descriptor,saved.size());
  std::memcpy(descriptor,descriptor+saved.size(),saved.size());
  const uint32_t one=1, two=2;
  const uint8_t marker=packet[0x24];
  std::memcpy(packet+8,&one,sizeof(one));
  packet[0x24]=0;
  launch(owner,0,packet,0,first);
  std::memcpy(descriptor,saved.data(),saved.size());
  std::memcpy(packet+8,&two,sizeof(two));
  packet[0x24]=marker;
}

inline uint64_t PresentFrame(void* owner,uint64_t id,const uint8_t* descriptor,void* fences,void* timing) {
  if (!ready) return present(owner,id,descriptor,fences,timing);
  const auto previous=submission;
  submission={owner,id};
  const auto result=present(owner,id,descriptor,fences,timing);
  submission=previous;
  return result;
}

inline HRESULT SubmitFrame(void* owner,void* device,void* state,const uint8_t* desc,uint32_t slot,void* timing) {
  const bool tracked = owner && submission.owner==owner && desc;
  const bool generated = tracked && desc[0xb8]!=0;
  const auto id=submission.id;
  LARGE_INTEGER begin{},end{};
  const bool trace_real=tracked && !generated && CapturePresentIdentity();
  if (trace_real) QueryPerformanceCounter(&begin);
  const auto status=submit(owner,device,state,desc,slot,timing);
  if (trace_real && status==S_OK && QueryPerformanceCounter(&end))
    MarkRealPresent(static_cast<uint64_t>(begin.QuadPart),static_cast<uint64_t>(end.QuadPart));
  if (!tracked) return status;
  const std::lock_guard guard(lock);
  if (status==S_OK && output_counts.owner==owner) {
    ++(generated ? output_counts.generated : output_counts.real);
  }
  auto& plan=plans[id%plans.size()];
  if (plan.owner!=owner || plan.id!=id) return status;
  const bool current=plan.epoch==counts.epoch;
  if (status!=S_OK) {
    if (current) ++counts.submit_failed;
    Reject(plan);
    return status;
  }
  // The real and generated submissions may complete in either order.
  const bool real_first=!generated && !plan.skip && !plan.completion.generated;
  const auto observed=plan.completion.Observe(generated,plan.skip);
  if (current) {
    counts.real+=observed.real;
    counts.generated+=observed.generated;
    counts.real_first+=real_first && observed.real;
    counts.late_generated+=observed.generated && plan.completion.real && !plan.skip;
    counts.duplicate+=observed.duplicate;
  }
  if (observed.unexpected || (observed.generated && (!plan.reconstructed || !plan.phase_seen)))
    Reject(plan);
  return status;
}

inline std::string_view Kernel(const uint8_t* context) {
  if (!context) return {};
  const auto* kernel=Load<const uint8_t*>(context,0x140);
  if (!kernel) return {};
  const auto size=Load<size_t>(kernel,0x20);
  if (!size || size>=128) return {};
  const auto* name=Load<size_t>(kernel,0x28)<16 ? reinterpret_cast<const char*>(kernel+0x10)
                                                : Load<const char*>(kernel,0x10);
  return name ? std::string_view{name,size} : std::string_view{};
}

template<size_t slot>
inline int DispatchStage(const uint8_t* context,void* arguments,void* list,uint32_t x,uint32_t y,uint32_t z) {
  if (worker.suppress) return 0;
  const auto name=worker.planned ? Kernel(context) : std::string_view{};
  // Run the complete shared color, motion and neural preparation. Skip only
  // the interpolation and reconstruction suffix of this real-only group.
  if (worker.skip && HasBothDescriptors(worker.packet) && name=="Kernel_EstimateIntermMvecsScatter") {
    const std::lock_guard guard(lock);
    const auto* plan=Find(worker.owner,worker.id);
    if (plan && plan->phase_seen) {
      worker.suppress=true;
      return 0;
    }
  }
  const auto status=dispatch[slot](context,arguments,list,x,y,z);
  if (name=="Kernel_OutputPushFine") {
    const std::lock_guard guard(lock);
    if (auto* plan=Find(worker.owner,worker.id)) {
      if (status==0 && !plan->reconstructed) {
        plan->reconstructed=true;
        if (plan->epoch==counts.epoch) ++counts.reconstructed;
      } else Reject(*plan);
    }
  }
  return status;
}

template<class F,size_t N> bool Add(HMODULE image,size_t offset,const uint8_t (&bytes)[N],
    const char* name,F replacement,F& original,hookpatch::Log log,bool install) {
  auto* entry=reinterpret_cast<uint8_t*>(image)+offset;
  if ((reinterpret_cast<uintptr_t>(entry)&7) || std::memcmp(entry,bytes,N) ||
      !hookpatch::PrologueLength(entry,5)) {
    if (log) {
      char line[160];
      std::snprintf(line,sizeof(line),"%s: unsupported atomic hook prologue",name);
      log(line);
    }
    return false;
  }
  return !install || hooks.Add(name,entry,reinterpret_cast<void*>(replacement),reinterpret_cast<void**>(&original),log);
}
}  // namespace detail

inline bool Available() { return detail::ready.load(); }

inline bool Install(size_t slot,HMODULE plugin,HMODULE verified_provider,hookpatch::Log log) {
  using namespace detail;
  if (slot>=2 || !plugin || !verified_provider) return false;
  const std::lock_guard installing(install_lock);
  if (dispatch_modules[slot]==verified_provider) return ready.load();
  constexpr uint8_t dispatch_bytes[]={0x40,0x53,0x55,0x57,0x41,0x56,0x48,0x81,0xec,0x88};
  const auto dispatch_fn = slot == 0 ? DispatchStage<0> : DispatchStage<1>;
  const char* dispatch_name = slot == 0
      ? "Sub-2x NGX history preparation (bundled)"
      : "Sub-2x NGX history preparation (cached)";
  if (ready) {
    if (!Add(verified_provider,0x314f0,dispatch_bytes,dispatch_name,dispatch_fn,dispatch[slot],log,false))
      return false;
    if (!Add(verified_provider,0x314f0,dispatch_bytes,dispatch_name,dispatch_fn,dispatch[slot],log,true))
      return false;
    dispatch_modules[slot]=verified_provider;
    return true;
  }
  constexpr uint8_t process_bytes[]={0x48,0x89,0x5c,0x24,0x10,0x55,0x56,0x57};
  constexpr uint8_t launch_bytes[]={0x48,0x89,0x5c,0x24,0x20,0x55,0x56,0x57};
  constexpr uint8_t pacer_bytes[]={0x48,0x83,0xec,0x58,0x48,0x8b,0x41,0x18};
  constexpr uint8_t enqueue_bytes[]={0x48,0x89,0x5c,0x24,0x10,0x48,0x89,0x6c,0x24,0x18};
  constexpr uint8_t present_bytes[]={0x40,0x55,0x53,0x56,0x57,0x41,0x54};
  constexpr uint8_t submit_bytes[]={0x48,0x89,0x5c,0x24,0x08,0x48,0x89,0x6c,0x24,0x10};
  const auto group=[&](bool install) {
    return Add(plugin,0x3dc80,process_bytes,"Sub-2x frame worker",ProcessFrame,process,log,install) &&
      Add(plugin,0x3cbf0,launch_bytes,"Sub-2x generated present filter",LaunchPresent,launch,log,install) &&
      Add(plugin,0x64ee0,pacer_bytes,"Sub-2x driver pacing count",Announce,set_pacer,log,install) &&
      Add(plugin,0x62e70,enqueue_bytes,"Sub-2x queued pacing count",EnqueuePresent,enqueue,log,install) &&
      Add(plugin,0x48840,present_bytes,"Sub-2x native submission identity",PresentFrame,present,log,install) &&
      Add(plugin,0x486a0,submit_bytes,"Sub-2x completed DXGI result",SubmitFrame,submit,log,install) &&
      Add(verified_provider,0x314f0,dispatch_bytes,dispatch_name,dispatch_fn,dispatch[slot],log,install);
  };
  if (!group(false)) return false;
  if (!group(true)) {
    hooks.RemoveAll(log);
    return false;
  }
  static constexpr uint8_t vsync_bytes[]{0x48,0x89,0x5c,0x24,0x08,0x48,0x89,0x74,0x24,0x10};
  if (Add(plugin,0x6b700,vsync_bytes,"Native asynchronous presentation policy",NativeVsyncDecision,vsync_decision,log,false))
    Add(plugin,0x6b700,vsync_bytes,"Native asynchronous presentation policy",NativeVsyncDecision,vsync_decision,log,true);
  RegisterPresentIdentity();
  dispatch_modules[slot]=verified_provider;
  ready=true;
  return true;
}

inline bool WorkerIdentity(void*& owner,uint64_t& id) {
  owner=detail::worker.owner;
  id=detail::worker.id;
  return owner!=nullptr;
}

inline uint64_t FrameId(void* owner) { return detail::Load<uint64_t>(owner,0x43f0); }

inline void BeginSelection() { detail::announce_skip=false; }

inline void EndMeasurement() {
  using namespace detail;
  const std::lock_guard guard(lock);
  if (counts.active) counts={counts.epoch+1};
}

inline bool Schedule(void* owner,bool skip,float phase,bool& repeated) {
  using namespace detail;
  if (!ready || !owner) return false;
  const auto id=Load<uint64_t>(owner,0x43f0);
  const std::lock_guard guard(lock);
  auto& plan=plans[id%plans.size()];
  repeated=plan.owner==owner && plan.id==id;
  if (repeated) {
    announce_skip=plan.skip;
    return true;
  }
  if (plan.owner==owner && plan.id>id) return false;
  if (plan.owner==owner && !plan.completion.Complete(plan.skip) && plan.epoch==counts.epoch) {
    if (!CanRetire(plan.id,id,plans.size())) return false;
    counts.missing_real+=!plan.completion.real;
    counts.missing_generated+=!plan.skip && !plan.completion.generated;
    counts.expired_reconstructed+=!plan.skip && !plan.completion.generated && plan.reconstructed;
  }
  if (!counts.active) {
    counts={counts.epoch+1};
    counts.active=true;
  }
  plan={owner,id,counts.epoch,phase,skip};
  ++counts.planned;
  announce_skip=skip;
  return true;
}

inline bool ConsumePhase(uint32_t index,uint32_t count,float stock,float& phase) {
  using namespace detail;
  if (!worker.planned) return false;
  const std::lock_guard guard(lock);
  auto* plan=Find(worker.owner,worker.id);
  if (plan && index==1 && count==1 && stock==.5f && !plan->phase_seen) {
    phase=plan->phase;
    plan->phase_seen=true;
    if (!plan->skip && plan->epoch==counts.epoch) ++counts.phase_changes;
  } else if (plan && index==1 && count==1 && stock==.5f && plan->phase_seen) {
    phase=plan->phase;
  } else if (plan) Reject(*plan);
  return true;
}

// Independently meter successful DXGI submissions for the same owner used
// by the fractional selector. Keep the completion ledger scoped to Sub-2x.
inline void BindSubmissionOwner(void* owner) {
  const std::lock_guard guard(detail::lock);
  if (detail::output_counts.owner!=owner) {
    detail::async_options_primary.store(nullptr,std::memory_order_relaxed);
    detail::async_options_secondary.store(nullptr,std::memory_order_relaxed);
    detail::output_counts={owner};
  }
}
inline bool SelectAsyncPresentation(bool enable) {
  using namespace detail;
  const uint8_t* primary=nullptr;
  const uint8_t* secondary=nullptr;
  if (enable && ready && vsync_decision) {
    const std::lock_guard guard(lock);
    auto* owner=output_counts.owner;
    if (owner) {
      const auto* context=Load<const uint8_t*>(owner,0x18);
      if (context) {
        if (const auto* pacer=Load<const uint8_t*>(context,0x118)) primary=pacer+0x62c;
        if (const auto* linked=Load<const uint8_t*>(context,0x20))
          if (const auto* pacer=Load<const uint8_t*>(linked,0x118)) secondary=pacer+0x62c;
      }
    }
  }
  async_options_primary.store(primary,std::memory_order_relaxed);
  async_options_secondary.store(secondary,std::memory_order_relaxed);
  return primary || secondary;
}

inline SubmissionCounts ReadSubmissions() {
  const std::lock_guard guard(detail::lock);
  return detail::output_counts;
}

inline Counts Read() {
  const std::lock_guard guard(detail::lock);
  return detail::counts;
}

inline void SetDfgMaxClamp(bool enable) {
  detail::dfg_clamp_max_one.store(enable, std::memory_order_relaxed);
}

inline bool DfgMaxClampActive() {
  return detail::dfg_clamp_max_one.load(std::memory_order_relaxed);
}

inline AnnounceTelemetry ReadAnnounceTelemetry() {
  return {
    detail::announce_total.load(std::memory_order_relaxed),
    detail::announce_clamped.load(std::memory_order_relaxed),
    detail::announce_last_target.load(std::memory_order_relaxed),
    detail::announce_last_orig_max.load(std::memory_order_relaxed),
    detail::announce_last_sent_max.load(std::memory_order_relaxed),
    detail::announce_last_slots.load(std::memory_order_relaxed),
  };
}

inline void Stop(bool exiting,hookpatch::Log log) {
  SetDfgMaxClamp(false);
  EndMeasurement();
  if (exiting) return;
  const std::lock_guard installing(detail::install_lock);
  detail::ready=false;
  detail::dispatch_modules[0]=detail::dispatch_modules[1]=nullptr;
  detail::dispatch[0]=detail::dispatch[1]=nullptr;
  detail::hooks.RemoveAll(log);
  UnregisterPresentIdentity();
}

}  // namespace hsf::sub2
