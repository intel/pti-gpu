//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#define INTEL_NO_MACRO_BODY
#define INTEL_ITTNOTIFY_API_PRIVATE
#define ITTAPI_CDECL __attribute__((visibility("default")))
#include "itt/itt_adapter.h"

#include <ittnotify.h>
#include <ittnotify_config.h>
#include <spdlog/spdlog.h>

#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "itt/itt_lib_env.h"
#include "pti_lib_handler.h"
#include "utils/utils.h"

namespace {

struct LoadTimeIttConfig {
  std::string pti_module_path_adapter_;
  itt_lib_env::IttCollectorConfig config_adapter_ =
      itt_lib_env::IttCollectorConfig::kConfigurationFailed;
  std::string configured_collector_path_adapter_;
};

// Registers this module as ittnotify collector when no collector was supplied
// externally. It must run before oneCCL makes its first ITT call.
class GlobalIttInitializer {
 public:
  static LoadTimeIttConfig Initialize() noexcept {
    LoadTimeIttConfig result;
    try {
      result.pti_module_path_adapter_ = utils::GetPathToSharedObject(Initialize);
      result.config_adapter_ = itt_lib_env::ConfigureIttCollector(result.pti_module_path_adapter_);
      result.configured_collector_path_adapter_ = utils::GetEnv(itt_lib_env::kIttLibEnvVarName);
    } catch (...) {
      result.config_adapter_ = itt_lib_env::IttCollectorConfig::kConfigurationFailed;
    }
    return result;
  }

  inline static const LoadTimeIttConfig configuration_adapter_ = Initialize();
};

// Design: ITT/PTI initialization and synchronization.
//
// ITT client initialization, PTI core initialization, and communication
// collection enablement are separate events. Each library that statically
// links ITT has its own __itt_global and initializes independently. ITT may
// initialize before or after the PTI core, and may create oneCCL::API later.
// __itt_api_init installs PTI callbacks only when the saved collector selection
// identifies PTI. If another collector was selected, PTI returns before changing
// the ITT client's domains or function table; PTI communication collection is
// unavailable in that configuration.
//
// Native ITT domains initially have nonzero flags to allow ITT initialization.
// The adapter caches one oneCCL::API domain and always reuses it. During each
// client's initialization, it scans native domains before installing callbacks
// and disables every native domain except the selected oneCCL domain.
// If no domain is cached, a later oneCCL::API request creates an adapter-owned
// domain.
//
// The adapter retains the associated __itt_global for string handles and
// their mutex. Each event forwarded to the already initialized core carries
// its __itt_domain*. The associated __itt_global stays in the adapter.
//
// The core maintains its collection state through
// IttCollector::SetCollectionEnabled(). The adapter separately maintains
// g_collection_enabled and the cached oneCCL::API domain's flags.
// For ptiViewEnable(PTI_VIEW_COMMUNICATION) and
// ptiViewDisable(PTI_VIEW_COMMUNICATION), the interface in pti_view_load.cc:
//   1. Calls the corresponding core entry point to enable or disable collection.
//   2. Only if the core returns PTI_SUCCESS, calls SetIttCollectionStateAdapter
//      with the requested state. This saves the state in g_collection_enabled
//      and, if a oneCCL domain is cached, updates its flags.
// A failed core request leaves the adapter's saved state and flags unchanged.
// The interface performs both calls; the core never calls back into the adapter.
//
// The adapter's saved state starts disabled and is retained even when no oneCCL
// domain is cached. When the adapter first selects a oneCCL::API domain, it sets
// domain->flags from that state (1 for enabled, 0 for disabled) before publishing
// the cached pointer. This lets a domain selected after collection was enabled
// start enabled. Later oneCCL::API domain-create requests return the cached
// domain without rewriting its flags.
//
// Explicit public PTI calls, such as ptiViewSetCallbacks(), may load libpti.so
// before collection is enabled. ITT activity never initiates loading.
// The adapter filters events to the selected oneCCL domain, then checks
// IsSuccessfullyInitialized() without constructing PtiLibHandler. If false,
// it drops the event without calling Instance(). If true, the core is already
// loaded and initialized, so Instance() and event forwarding cannot trigger
// its loading. Domain and string-handle creation never enter the core.
//
// Readiness and enablement have different meanings. A ready core can have
// communication collection disabled. domain->flags remains the ITT macro's
// on/off switch. The core also checks its atomic collection state because a
// call may have passed the ITT flag check before collection was disabled.
//
// Synchronization and lock order:
//   - The control mutex in pti_view_load.cc serializes the core enable/disable
//     operation and the subsequent adapter update. PtiLibHandler initialization
//     happens before taking this mutex, keeping core loading outside it.
//   - CclCacheMutex() protects selection of the cached oneCCL::API __itt_domain
//     and its associated __itt_global, saved collection state, and all PTI flag
//     writes. Domain selection and collection state updates therefore cannot
//     miss one another. Atomic pointer publication serves event and string-handle
//     paths that read the cache without taking this mutex.
//   - Native scanning takes the client ITT mutex, then CclCacheMutex().
//     Collection control takes the interface mutex, calls the core without
//     CclCacheMutex(), then takes CclCacheMutex() for the adapter update.
//     Never enter the core or acquire a client ITT mutex while holding
//     CclCacheMutex(); doing so could reverse those orders.
//
// ITT macros read the volatile domain->flags before entering the adapter.
// CclCacheMutex() serializes PTI's writes. A concurrent macro read still races
// with a write because the macro does not take that mutex.
//
// Before enabling or disabling PTI_VIEW_COMMUNICATION, block new ITT calls
// on the cached oneCCL::API domain and let in-flight calls finish.
// Resume ITT calls after the enable or disable call returns.
//
// During __itt_api_init, the adapter also writes flags while scanning the
// client's native domains. Synchronize this initialization with other threads
// that may read those domains' flags through ITT macros. This includes domains
// whose events PTI will discard: the macro reads flags before PTI can filter
// the event.
//
// Lifetime contract: PTI remains loaded for the process lifetime. Selected
// native ITT globals, domains, and string handles must also remain valid for
// that lifetime; the adapter retains pointers without taking ownership.
// Fallback storage belongs to the adapter and shares PTI's lifetime.
static std::atomic<__itt_global *> g_itt_global_of_ccl_domain{nullptr};
static std::atomic<const __itt_domain *> g_ccl_domain_cached{nullptr};
// Protected by CclCacheMutex(), along with domain selection and flag updates.
static bool g_collection_enabled = false;

static const char *kNoIttGlobalOfCclDomainString = "No IttGlobalOfCclDomain available";
static const char *const kCclDomainString = "oneCCL::API";

static std::mutex &CclCacheMutex() {
  static std::mutex mutex;
  return mutex;
}

// Caller holds CclCacheMutex(). Initialize flags before publishing the domain
// and its associated __itt_global pointers.
static void StoreCclGlobalAndDomainIfUnset(__itt_global *g, __itt_domain *domain) {
  if (g_itt_global_of_ccl_domain.load(std::memory_order_relaxed) == nullptr) {
    domain->flags = g_collection_enabled ? 1 : 0;
    g_ccl_domain_cached.store(domain, std::memory_order_release);
    g_itt_global_of_ccl_domain.store(g, std::memory_order_release);
  }
}

// The domain-create callback has no client argument. When no native oneCCL
// domain is known, own its domain, string handles and mutex in the adapter.
// This global is storage only; it is never passed to __itt_api_init.
struct LateCclDomainStorage {
  __itt_global global{};
  __itt_domain domain{};

  LateCclDomainStorage() {
    if (const int result = pthread_mutex_init(&global.mutex, nullptr); result != 0) {
      SPDLOG_ERROR("Failed to initialize the fallback oneCCL ITT domain mutex (error {})", result);
      return;
    }
    domain.nameA = kCclDomainString;
    global.domain_list = &domain;
  }
};

}  // namespace

itt_lib_env::IttCollectorConfig itt_lib_env::GetIttCollectorConfig() {
  return GlobalIttInitializer::configuration_adapter_.config_adapter_;
}

const std::string &itt_lib_env::GetSelectedIttCollectorPath() {
  return GlobalIttInitializer::configuration_adapter_.configured_collector_path_adapter_;
}

const std::string &itt_lib_env::GetPtiIttCollectorPath() {
  return GlobalIttInitializer::configuration_adapter_.pti_module_path_adapter_;
}

void ITTAPI SetIttCollectionStateAdapter(bool enabled) {
  // Called by the interface after a successful core view change.
  // Never enter the core or take a client's ITT mutex here.
  std::lock_guard<std::mutex> lock(CclCacheMutex());
  if (g_collection_enabled == enabled) {
    return;
  }
  g_collection_enabled = enabled;
  auto *domain = const_cast<__itt_domain *>(g_ccl_domain_cached.load(std::memory_order_relaxed));
  if (domain != nullptr) {
    domain->flags = enabled ? 1 : 0;
  }
}

// Helper template to forward ITT calls with domain check (only forwards oneCCL::API domain)
template <typename Func, typename... Args>
static void ForwardIttCallIfCclDomain(const __itt_domain *domain, Func handler_member_ptr,
                                      Args &&...args) {
  if (domain) {
    if (g_ccl_domain_cached.load(std::memory_order_acquire) == domain) {
      if (pti::PtiLibHandler::IsSuccessfullyInitialized()) {
        auto &handler = pti::PtiLibHandler::Instance();
        auto func = handler.*handler_member_ptr;
        if (func) {
          func(std::forward<Args>(args)...);
        }
      }

    } else {
      SPDLOG_DEBUG(
          "{}() Adapter Non-standard domain (global unknown): domain_name: {}, "
          "domain ptr: {} - Apply domain->flags = 0 ",
          __FUNCTION__, domain->nameA, static_cast<const void *>(domain));
      // Serialize PTI's flag writers. ITT macro reads remain unsynchronized.
      std::lock_guard<std::mutex> lock(CclCacheMutex());
      if (g_ccl_domain_cached.load(std::memory_order_relaxed) != domain) {
        auto *mutable_domain = const_cast<__itt_domain *>(domain);
        mutable_domain->flags = 0;
      }
    }
  }
}

// Adapter functions that wrap handler calls
static void ITTAPI itt_task_begin_adapter(const __itt_domain *domain, __itt_id taskid,
                                          __itt_id parentid, __itt_string_handle *name) {
  SPDLOG_DEBUG("{}() Adapter - domain_name: {}, domain ptr: {}, task_name: {}", __FUNCTION__,
               domain ? domain->nameA : "NULL", static_cast<const void *>(domain),
               name ? name->strA : "NULL");
  ForwardIttCallIfCclDomain(domain, &pti::PtiLibHandler::itt_task_begin_, domain, taskid, parentid,
                            name);
}

static void ITTAPI itt_task_end_adapter(const __itt_domain *domain) {
  SPDLOG_DEBUG("{}() Adapter - domain_name: {}, domain ptr: {}", __FUNCTION__,
               domain ? domain->nameA : "NULL", static_cast<const void *>(domain));
  ForwardIttCallIfCclDomain(domain, &pti::PtiLibHandler::itt_task_end_, domain);
}

static void ITTAPI itt_metadata_add_adapter(const __itt_domain *domain, __itt_id id,
                                            __itt_string_handle *key, __itt_metadata_type type,
                                            size_t count, void *data) {
  SPDLOG_DEBUG("{}() Adapter - domain: {}, key: {}", __FUNCTION__, domain ? domain->nameA : "NULL",
               key ? key->strA : "NULL");
  ForwardIttCallIfCclDomain(domain, &pti::PtiLibHandler::itt_metadata_add_, domain, id, key, type,
                            count, data);
}

[[maybe_unused]] static std::string DumpIttStringHandlesOfCclDomainGlobal() {
  __itt_global *g = g_itt_global_of_ccl_domain.load(std::memory_order_acquire);
  if (g == nullptr) {
    return kNoIttGlobalOfCclDomainString;
  }

  std::string result = "\nString handle list:\n";
  __itt_mutex_lock(&(g->mutex));

  int count = 0;
  for (__itt_string_handle *h = g->string_list; h != nullptr; h = h->next) {
    result += "  [" + std::to_string(count) + "] " + (h->strA ? h->strA : "NULL") + "\n";
    count++;
  }

  if (count == 0) {
    result += "  (empty string handle list)\n";
  } else {
    result += "  Total string handles: " + std::to_string(count);
  }

  __itt_mutex_unlock(&(g->mutex));
  return result;
}

static __itt_string_handle *ITTAPI itt_string_handle_create_adapter(const char *name) {
  SPDLOG_DEBUG("{}() - name: {}", __FUNCTION__, name ? name : "NULL");

  // oneCCL creates oneCCL::API before requesting task or metadata handles.
  // Until PTI selects that domain, this callback returns nullptr.
  __itt_global *g = g_itt_global_of_ccl_domain.load(std::memory_order_acquire);
  if (g == nullptr || name == nullptr) {
    return nullptr;
  }

  __itt_string_handle *h_tail = nullptr, *h = nullptr;

  __itt_mutex_lock(&(g->mutex));
  for (h_tail = nullptr, h = g->string_list; h != nullptr; h_tail = h, h = h->next) {
    if (h->strA != nullptr && !__itt_fstrcmp(h->strA, name)) break;
  }
  if (h == nullptr) {
    NEW_STRING_HANDLE_A(g, h, h_tail, name);
  }
  __itt_mutex_unlock(&(g->mutex));

  SPDLOG_DEBUG("{}() {}", __FUNCTION__, DumpIttStringHandlesOfCclDomainGlobal());
  return h;
}

// After ITT initialization, even an existing domain must be returned by the
// collector. Keep unsupported names disabled without entering the PTI core.
static __itt_domain *ITTAPI itt_domain_create_adapter(const char *name) {
  if (name == nullptr) {
    return nullptr;
  }
  if (std::strcmp(name, kCclDomainString) != 0) {
    static __itt_domain disabled_domain{};
    return &disabled_domain;
  }

  static LateCclDomainStorage storage;
  std::lock_guard<std::mutex> lock(CclCacheMutex());
  if (storage.global.domain_list != nullptr) {
    StoreCclGlobalAndDomainIfUnset(&storage.global, storage.global.domain_list);
  }
  return const_cast<__itt_domain *>(g_ccl_domain_cached.load(std::memory_order_relaxed));
}

static void FillFuncPtrPerLib(__itt_global *p) {
  SPDLOG_TRACE("{}() Adapter:", __FUNCTION__);
  __itt_api_info *api_list = static_cast<__itt_api_info *>(p->api_list_ptr);

  // Static lookup table for ITT function mappings to adapter functions
  static const std::unordered_map<std::string_view, void *> itt_function_map = {
      {"__itt_task_begin", reinterpret_cast<void *>(&itt_task_begin_adapter)},
      {"__itt_task_end", reinterpret_cast<void *>(&itt_task_end_adapter)},
      {"__itt_string_handle_create", reinterpret_cast<void *>(&itt_string_handle_create_adapter)},
      {"__itt_domain_create", reinterpret_cast<void *>(&itt_domain_create_adapter)},
      {"__itt_metadata_add", reinterpret_cast<void *>(&itt_metadata_add_adapter)}};

  for (int i = 0; api_list[i].name != NULL; i++) {
    void *func_ptr = nullptr;

    // Try to find in ITT function map first
    auto it = itt_function_map.find(api_list[i].name);
    if (it != itt_function_map.end()) {
      func_ptr = it->second;
    } else {
      // Fallback to original behavior for non-ITT functions
      func_ptr = static_cast<void *>(__itt_get_proc(p->lib, api_list[i].name));
    }

    // Use null_func if we didn't find a valid function pointer
    if (!func_ptr) {
      func_ptr = api_list[i].null_func;
    }

    *(api_list[i].func_ptr) = func_ptr;
  }
}

//
// Each independently linked ITT client owns a __itt_global. Retain its native
// oneCCL domain and owning mutex when present. Otherwise domain_create will
// supply adapter-owned storage on the first actual oneCCL domain request.
// Only the cached oneCCL domain follows communication collection state.
// The adapter owns all flag updates; the core never receives the owning global.
//
static void InitializeDomainsAndCacheCclDomain(__itt_global *p) {
  [[maybe_unused]] int count = 0;
  __itt_mutex_lock(&(p->mutex));
  {
    // Lock order is client ITT mutex, then cache mutex. State updates
    // take only the cache mutex, so they cannot invert this order.
    std::lock_guard<std::mutex> lock(CclCacheMutex());
    for (__itt_domain *h = p->domain_list; h != nullptr; h = h->next) {
      if (h->nameA != nullptr && !std::strcmp(h->nameA, kCclDomainString)) {
        StoreCclGlobalAndDomainIfUnset(p, h);
      }
      h->flags = (h == g_ccl_domain_cached.load(std::memory_order_relaxed) && g_collection_enabled)
                     ? 1
                     : 0;
      count++;
    }
  }
  __itt_mutex_unlock(&(p->mutex));
  SPDLOG_DEBUG("{}() processed {} domains", __FUNCTION__, count);
}

ITT_EXTERN_C void ITTAPI __itt_api_init(__itt_global *p,
                                        [[maybe_unused]] __itt_group_id init_groups) {
  SPDLOG_DEBUG("{}() Adapter: {}", __FUNCTION__, p ? "non-NULL" : "NULL");
  if (p == nullptr) {
    return;
  }

  switch (itt_lib_env::GetIttCollectorConfig()) {
    case itt_lib_env::IttCollectorConfig::kConfigurationFailed:
      SPDLOG_WARN("{}() Failed to configure {}; PTI oneCCL tracing is disabled", __FUNCTION__,
                  itt_lib_env::kIttLibEnvVarName);
      return;
    case itt_lib_env::IttCollectorConfig::kExternalNotFound:
    case itt_lib_env::IttCollectorConfig::kExternalLibrary:
    case itt_lib_env::IttCollectorConfig::kUnresolvedLibraryName:
      // ITT normally calls the selected external collector instead of PTI.
      // Return defensively if PTI initializer is invoked directly.
      return;
    case itt_lib_env::IttCollectorConfig::kAlreadyPti:
    case itt_lib_env::IttCollectorConfig::kSetByPti:
      break;
  }

  // Cache native domains before publishing the domain-create callback to
  // other threads, so they cannot select fallback storage ahead of this scan.
  InitializeDomainsAndCacheCclDomain(p);
  FillFuncPtrPerLib(p);
}
