#pragma once
#include <windows.h>
#include <atomic>
#include <algorithm>
#include <cstdint>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace R5RPluginLifecycle
{
using OwnerId = uint64_t;
inline thread_local OwnerId currentOwner = 0;
inline std::recursive_mutex& CallbackMutex() { static std::recursive_mutex mutex; return mutex; }

struct Scope
{
    explicit Scope(OwnerId owner) : previous(currentOwner) { currentOwner = owner; }
    ~Scope() { currentOwner = previous; }
    Scope(const Scope&) = delete;
    OwnerId previous;
};

struct ModuleLease
{
    explicit ModuleLease(HMODULE module) : module(module) {}
    ~ModuleLease() { if (module) FreeLibrary(module); }
    ModuleLease(const ModuleLease&) = delete;
    static std::shared_ptr<ModuleLease> Capture(const void* address)
    {
        HMODULE module{};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            reinterpret_cast<LPCWSTR>(address), &module)) return {};
        return std::make_shared<ModuleLease>(module);
    }
    HMODULE module{};
    void KeepUntilExit()
    {
        HMODULE pinned{};
        if (module) GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(module), &pinned);
    }
};

enum class State { Loading, Active, Rejected, Retiring, Retained, Retired };
struct Registration;
struct Owner
{
    Owner(OwnerId id, std::string name, std::string mod) : id(id), name(std::move(name)), mod(std::move(mod)) {}
    const OwnerId id;
    const std::string name, mod;
    std::atomic<State> state{State::Loading};
    // Published before Active and immutable afterward. An in-flight callback
    // owns this record, so main plus imported dependencies survive its return.
    std::shared_ptr<void> filePin;
    std::shared_ptr<ModuleLease> main; // Destroyed before the file pin.
    std::vector<std::weak_ptr<Registration>> registrations;
    std::vector<std::shared_ptr<ModuleLease>> codeModules;
    std::mutex invocationMutex;
    std::condition_variable idle;
    size_t activeCalls = 0;
};
using OwnerPtr = std::shared_ptr<Owner>;

struct Registration
{
    Registration(uint64_t id, OwnerPtr owner, std::shared_ptr<ModuleLease> code) :
        id(id), owner(std::move(owner)), code(std::move(code)) {}
    bool Live() const { return !removed.load() && owner->state.load() == State::Active; }
    const uint64_t id;
    const OwnerPtr owner;
    // A delegated helper may not be an implicit main-DLL dependency. Retain
    // the actual callback code independently of the registering owner.
    const std::shared_ptr<ModuleLease> code;
    std::atomic<bool> removed{false};
};

struct Invocation
{
    explicit Invocation(const std::shared_ptr<Registration>& registration) : owner(registration ? registration->owner : OwnerPtr{})
    {
        if (!owner) return;
        std::lock_guard<std::mutex> lock(owner->invocationMutex);
        if (registration->Live()) { ++owner->activeCalls; acquired = true; }
    }
    ~Invocation()
    {
        if (!acquired) return;
        std::lock_guard<std::mutex> lock(owner->invocationMutex);
        if (--owner->activeCalls == 0) owner->idle.notify_all();
    }
    OwnerPtr owner;
    bool acquired = false;
};

template<class Function, class... Args>
auto Invoke(std::shared_ptr<Registration> registration, Function function, Args&&... args)
    -> decltype(function(std::forward<Args>(args)...))
{
    using Result = decltype(function(std::forward<Args>(args)...));
    Invocation invocation(registration);
    if (!invocation.acquired) return Result();
    Scope scope(registration->owner->id);
    return function(std::forward<Args>(args)...);
}

// Stable lookup for already mapped global plugins. No caller traverses the
// mutable CPluginSystem instance vector from a legacy worker thread.
class LegacyOwners
{
public:
    void Publish(HMODULE module, const OwnerPtr& owner)
    {
        if (!module || !owner || !owner->mod.empty()) return;
        OwnerPtr replaced;
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto& slot = owners[module];
            replaced = std::move(slot);
            slot = owner;
        } // A last owner/module lease is released only after unlocking.
    }
    OwnerPtr Resolve(const void* function)
    {
        // DLL APIs take the Windows loader lock. Never call them while holding
        // either our lookup mutex or the callback mutex (DllMain can register).
        auto code = ModuleLease::Capture(function);
        if (!code) return {};
        std::lock_guard<std::mutex> lock(mutex);
        const auto found = owners.find(code->module);
        return found == owners.end() ? OwnerPtr{} : found->second;
        // lock is destroyed before the earlier-declared temporary code lease.
    }
    void Remove(OwnerId id)
    {
        std::vector<OwnerPtr> released;
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (auto it = owners.begin(); it != owners.end();)
                if (it->second->id == id)
                { released.push_back(std::move(it->second)); it = owners.erase(it); }
                else ++it;
        }
    }
    void Clear()
    {
        std::unordered_map<HMODULE, OwnerPtr> released;
        { std::lock_guard<std::mutex> lock(mutex); released.swap(owners); }
    }
private:
    std::mutex mutex;
    std::unordered_map<HMODULE, OwnerPtr> owners;
};

class Registry
{
public:
    OwnerPtr NewOwner(std::string name, std::string mod = {})
    {
        auto owner = std::make_shared<Owner>(nextOwner.fetch_add(1), std::move(name), std::move(mod));
        std::lock_guard<std::mutex> lock(mutex);
        owners[owner->id] = owner;
        if (!owner->mod.empty()) processRestartRequired = true;
        return owner;
    }
    OwnerPtr Find(OwnerId id)
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto found = owners.find(id);
        return found == owners.end() ? OwnerPtr{} : found->second.lock();
    }
    OwnerPtr ScopedOwner() { return Find(currentOwner); }
    OwnerPtr ResolveCallbackOwner(const void* function, LegacyOwners& globals)
    {
        if (auto owner = ScopedOwner()) return owner;
        return globals.Resolve(function);
    }
    std::shared_ptr<Registration> Register(const void* function, const OwnerPtr& legacyGlobal = {})
    {
        if (!function) return {};
        // Capture before CallbackMutex: DllMain owns the loader lock and may
        // itself register. The temporary capture also survives deduplication
        // until after the mutex guard is destroyed, so FreeLibrary stays out.
        auto captured = ModuleLease::Capture(function);
        if (!captured) return {};
        std::lock_guard<std::recursive_mutex> lock(CallbackMutex());
        if (!accepting.load()) return {};
        const OwnerId scoped = currentOwner;
        auto owner = scoped ? Find(scoped) : legacyGlobal;
        if (!owner || (owner->state != State::Loading && owner->state != State::Active)) return {};
        const auto existing = std::find_if(owner->codeModules.begin(), owner->codeModules.end(),
            [&](const auto& known) { return known->module == captured->module; });
        auto code = existing != owner->codeModules.end() ? *existing : captured;
        if (existing == owner->codeModules.end()) owner->codeModules.push_back(code);
        owner->registrations.erase(std::remove_if(owner->registrations.begin(), owner->registrations.end(),
            [](const auto& weak) { return weak.expired(); }), owner->registrations.end());
        auto registration = std::make_shared<Registration>(nextRegistration.fetch_add(1), owner, std::move(code));
        owner->registrations.push_back(registration);
        return registration;
    }
    void Cancel(const OwnerPtr& owner, State state = State::Rejected)
    {
        std::lock_guard<std::recursive_mutex> lock(CallbackMutex());
        { std::lock_guard<std::mutex> active(owner->invocationMutex); owner->state = state; }
        for (const auto& weak : owner->registrations)
            if (auto registration = weak.lock()) registration->removed = true;
    }
    void Retain(const OwnerPtr& owner)
    {
        Cancel(owner, State::Retained);
        processRestartRequired = true;
        if (owner->main) owner->main->KeepUntilExit();
        for (const auto& code : owner->codeModules) code->KeepUntilExit();
        // Deliberately process lifetime: SDK static destruction must not close
        // file pins or free a refused plugin's code/dependencies from DllMain.
        static std::mutex retainedMutex;
        std::lock_guard<std::mutex> lock(retainedMutex);
        static auto* retained = new std::vector<OwnerPtr>;
        retained->push_back(owner);
    }
    bool CanStart() const { return !(shutdownSeen.load() && processRestartRequired.load()); }
    bool BeginStartup()
    {
        if (!CanStart()) return false;
        accepting = true;
        return true;
    }
    void BeginShutdown() { accepting = false; shutdownSeen = true; }
    bool RestartRequired() const { return processRestartRequired.load(); }
    bool WaitForIdle(const OwnerPtr& owner)
    {
        if (currentOwner == owner->id) return false; // Never unload from itself.
        std::unique_lock<std::mutex> lock(owner->invocationMutex);
        owner->idle.wait(lock, [&] { return owner->activeCalls == 0; });
        return true;
    }
    bool Unload(const OwnerPtr& owner, const std::function<bool()>& onUnload,
        const std::function<void(OwnerId)>& remove)
    {
        Cancel(owner, State::Retiring);
        remove(owner->id);
        if (!WaitForIdle(owner)) { Retain(owner); return false; }
        Scope scope(owner->id);
        if (!onUnload()) { Retain(owner); return false; }
        owner->state = State::Retired;
        return true;
    }

    // The transaction begins before LoadLibrary: imported/helper DLL DllMain
    // registrations get the same provenance as the later main OnLoad call.
    bool Load(const OwnerPtr& owner, const std::function<HMODULE()>& map,
        const std::function<void(HMODULE)>& mapped, const std::function<bool(HMODULE)>& onLoad,
        const std::function<bool(HMODULE)>& onUnload, const std::function<void(OwnerId)>& remove)
    {
        OwnerId empty = 0;
        if (!loadingOwner.compare_exchange_strong(empty, owner->id)) { Cancel(owner); return false; }
        struct Finish { std::atomic<OwnerId>& current; ~Finish() { current = 0; } } finish{loadingOwner};
        Scope scope(owner->id);
        HMODULE module = map();
        if (module)
        {
            owner->main = std::make_shared<ModuleLease>(module); // Adopt the loader's reference.
            mapped(module);
        }
        if (module && onLoad(module)) { owner->state = State::Active; return true; }
        Cancel(owner);
        remove(owner->id); // Includes every helper/dependency registration.
        // Missing/refused cleanup is not proof that threads/closures stopped.
        // Keep the image, its dependencies and file descriptor until process exit.
        if (module)
        {
            // Registrations cannot yet be invoked while Loading, but using
            // the same cleanup transaction also rejects OnUnload additions.
            owner->state = State::Retiring;
            if (!onUnload(module)) Retain(owner);
            else owner->state = State::Retired;
        }
        else if (!owner->codeModules.empty()) Retain(owner);
        else owner->state = State::Retired;
        return false;
    }
private:
    std::atomic<OwnerId> nextOwner{1}, loadingOwner{0};
    std::atomic<uint64_t> nextRegistration{1};
    std::atomic<bool> accepting{true}, shutdownSeen{false}, processRestartRequired{false};
    std::mutex mutex;
    std::unordered_map<OwnerId, std::weak_ptr<Owner>> owners;
};
}
