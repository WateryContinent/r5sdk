#pragma once
#include "ipluginsystem.h"
#include "plugin_lifecycle.h"
#include "modplugin_file.h"

#define PLUGIN_INSTALL_DIR "bin\\x64_retail\\plugins"

class CModAppSystemGroup;
class CServer;
class CClient;
class CPlayer;
class CSquirrelVM;
struct user_creds_s;
struct ScriptClassDescriptor_t;
struct RuiInstance_s;

template<typename T>
class CPluginCallbackList
{
public:
    // High-frequency dispatch holds an immutable list while callbacks run.
    // Registration liveness is still checked on every invocation.
    std::shared_ptr<const std::vector<T>> Snapshot() const
    {
        return std::atomic_load(&published);
    }
    std::vector<T> operator!() const
    {
        std::lock_guard<std::recursive_mutex> lock(R5RPluginLifecycle::CallbackMutex());
        return callbacks;
    }
    void Add(T callback)
    {
        std::lock_guard<std::recursive_mutex> lock(R5RPluginLifecycle::CallbackMutex());
        callbacks.push_back(std::move(callback));
        Publish();
    }
    template<class Function> void Remove(Function function, R5RPluginLifecycle::OwnerId owner)
    {
        std::vector<T> released;
        {
            std::lock_guard<std::recursive_mutex> lock(R5RPluginLifecycle::CallbackMutex());
            for (auto it = callbacks.begin(); it != callbacks.end(); ++it)
                if (it->Pointer() == function && it->Owner()->id == owner)
                {
                    it->Registration()->removed = true;
                    released.push_back(std::move(*it));
                    callbacks.erase(it);
                    Publish();
                    break;
                }
        }
    }
    void RemoveOwner(R5RPluginLifecycle::OwnerId owner)
    {
        std::vector<T> released;
        {
            std::lock_guard<std::recursive_mutex> lock(R5RPluginLifecycle::CallbackMutex());
            for (auto it = callbacks.begin(); it != callbacks.end();)
                if (it->Owner()->id == owner)
                {
                    it->Registration()->removed = true;
                    released.push_back(std::move(*it));
                    it = callbacks.erase(it);
                }
                else ++it;
            if (!released.empty()) Publish();
        }
    }
    void Clear()
    {
        std::vector<T> released;
        {
            std::lock_guard<std::recursive_mutex> lock(R5RPluginLifecycle::CallbackMutex());
            for (auto& callback : callbacks) callback.Registration()->removed = true;
            released.swap(callbacks);
            Publish();
        }
    }

private:
    void Publish()
    {
        std::atomic_store(&published, callbacks.empty() ? std::shared_ptr<const std::vector<T>>{} :
            std::make_shared<const std::vector<T>>(callbacks));
    }
    std::shared_ptr<const std::vector<T>> published;
    std::vector<T> callbacks;
};

template<typename T>
class CPluginCallback
{
public:
    CPluginCallback(T function, std::shared_ptr<R5RPluginLifecycle::Registration> registration) :
        function(function), registration(std::move(registration))
    {
        wchar_t path[MAX_OSPATH]{};
        GetModuleFileNameW(this->registration->code->module, path, MAX_OSPATH);
        moduleName = path;
    }
    struct BoundFunction
    {
        T function;
        std::shared_ptr<R5RPluginLifecycle::Registration> registration;
        template<class... Args> auto operator()(Args&&... args) const -> decltype(function(std::forward<Args>(args)...))
        { return R5RPluginLifecycle::Invoke(registration, function, std::forward<Args>(args)...); }
    };
    BoundFunction Function() const { return {function, registration}; }
    T Pointer() const { return function; }
    const wchar_t* ModuleName() const { return moduleName.c_str(); }
    uint64_t Id() const { return registration->id; }
    R5RPluginLifecycle::OwnerPtr Owner() const { return registration->owner; }
    std::shared_ptr<R5RPluginLifecycle::Registration> Registration() const { return registration; }
    explicit operator bool() const { return function && registration && registration->Live(); }
private:
    T function;
    std::shared_ptr<R5RPluginLifecycle::Registration> registration;
    std::wstring moduleName;
};

class CPluginSystem : public IPluginSystem
{
public:
	struct PluginInstance_t
	{
		PluginInstance_t(const char* pName, const char* pPath, const char* pDescription = "")
			: moduleHandle()
            , name(pName)
			, path(pPath)
			, description(pDescription)
			, isLoaded(false)
		{
		};

		// Might wanna make a status code system.
		typedef bool(*OnLoad)(const char*, const char*);
		typedef bool(*OnUnload)();

		CModule moduleHandle;
		CUtlString name;
		CUtlString path;
		CUtlString description;
        R5RPluginLifecycle::OwnerPtr owner;
        std::shared_ptr<R5RModPlugin::File> filePin;
        std::shared_ptr<R5RModPlugin::PhysicalIdentity> physical;
        CUtlString modId;
		bool isLoaded; // [ PIXIE ]: I don't like this and it's bad.
		// I will make a module manager later which will grab all modules from the process and adds each module / removes module that passes through DLLMain.
	};

	void Init();
	void Shutdown();
    bool CanStart() const { return lifecycle.CanStart(); }
    std::shared_ptr<R5RPluginLifecycle::Registration> RegisterOwnedCallback(const void* fn)
    { return lifecycle.Register(fn, CallbackOwner(fn)); }
    void CaptureCreateCallbacks();
    void ShutdownModInstances();
    void RunDestroyCallbacks(CModAppSystemGroup* group, bool modOwned);
    void LoadModPlugins();
    void RunNewCreateCallbacks(CModAppSystemGroup* group);
    bool HasModPlugins() const { return m_HasModPlugins || m_ModStartup; }

	bool LoadInstance(PluginInstance_t& pluginInst, const wchar_t* verifiedPath = nullptr);
	bool UnloadInstance(PluginInstance_t& pluginInst);
	bool ReloadInstance(PluginInstance_t& pluginInst);

	void InstallCallback(PluginOperation_s* const pio);
	void RemoveCallback(PluginOperation_s* const pio);

	CUtlVector<PluginInstance_t>& GetInstances();

	// Implements IPluginSystem
	virtual void* RunOperation(PluginOperation_s* const pio);
	virtual void CoreMsgV(LogType_t logType, LogLevel_t logLevel, eDLL_T context,
		const char* pszLogger, const char* pszFormat, va_list args, const UINT exitCode, const char* pszUptimeOverride);

#define CREATE_PLUGIN_CALLBACK(typeName, type, funcName, varName) public: using typeName = type; CPluginCallbackList<CPluginCallback<typeName>>& funcName() { return varName; } private: CPluginCallbackList<CPluginCallback<typeName>> varName;

	CREATE_PLUGIN_CALLBACK(OnCreateFn, bool(*)(CModAppSystemGroup*), GetCreateCallbacks, createCallbacks);
	CREATE_PLUGIN_CALLBACK(OnDestroyFn, bool(*)(CModAppSystemGroup*), GetDestroyCallbacks, destroyCallbacks);

	CREATE_PLUGIN_CALLBACK(OnConnectClientFn, bool(*)(CServer*, CClient*, user_creds_s*), GetConnectClientCallbacks, connectClientCallbacks);
	CREATE_PLUGIN_CALLBACK(OnChatMessageFn, bool(*)(CPlayer*, const char*, bool), GetChatMessageCallbacks, chatMessageCallbacks);

	CREATE_PLUGIN_CALLBACK(OnRegisterSharedScriptFunctionsFn, void(*)(CSquirrelVM*), GetRegisterSharedScriptFuncsCallbacks, registerSharedScriptFuncsCallbacks);
	CREATE_PLUGIN_CALLBACK(OnRegisterServerScriptFunctionsFn, void(*)(CSquirrelVM*), GetRegisterServerScriptFuncsCallbacks, registerServerScriptFuncsCallbacks);
	CREATE_PLUGIN_CALLBACK(OnRegisterClientScriptFunctionsFn, void(*)(CSquirrelVM*), GetRegisterClientScriptFuncsCallbacks, registerClientScriptFuncsCallbacks);
	CREATE_PLUGIN_CALLBACK(OnRegisterUIScriptFunctionsFn, void(*)(CSquirrelVM*), GetRegisterUIScriptFuncsCallbacks, registerUIScriptFuncsCallbacks);
	CREATE_PLUGIN_CALLBACK(OnServerFrameFn, void(*)(CServer*), GetServerFrameCallbacks, serverFrameCallbacks);

	CREATE_PLUGIN_CALLBACK(OnRegisterWeaponClassFn, void(*)(ScriptClassDescriptor_t*, bool), GetRegisterWeaponClassCallbacks, registerWeaponClassCallbacks);
	CREATE_PLUGIN_CALLBACK(OnLevelShutdownFn, void(*)(bool), GetLevelShutdownCallbacks, levelShutdownCallbacks);
	CREATE_PLUGIN_CALLBACK(OnClientFrameStageFn, void(*)(int), GetClientFrameStageCallbacks, clientFrameStageCallbacks);
	CREATE_PLUGIN_CALLBACK(OnParticleSystemInitFn, void(*)(), GetParticleSystemInitCallbacks, particleSystemInitCallbacks);
	CREATE_PLUGIN_CALLBACK(OnRuiDrawFn, void(*)(RuiInstance_s*), GetRuiDrawCallbacks, ruiDrawCallbacks);

#undef CREATE_PLUGIN_CALLBACK

private:
	CUtlVector<PluginInstance_t> m_Instances;
    R5RPluginLifecycle::Registry lifecycle;
    R5RPluginLifecycle::LegacyOwners globalOwners;
    R5RPluginLifecycle::OwnerPtr CallbackOwner(const void* function);
    void RemoveOwnerCallbacks(R5RPluginLifecycle::OwnerId owner);
    void ClearCallbacks();
public:
    void WeaponClassReady(ScriptClassDescriptor_t* descriptor, bool server);
    void FinishStartup();
private:
    std::vector<uint64_t> m_CreatedCallbacks;
    // Native class construction can precede the mod loader on cold startup.
    ScriptClassDescriptor_t* m_WeaponClasses[2]{};
    bool m_PluginsCreated = false;
    bool m_HasModPlugins = false;
    bool m_ModStartup = false;
};
extern CPluginSystem g_PluginSystem;

FORCEINLINE CPluginSystem* PluginSystem()
{
	return &g_PluginSystem;
}

// Monitor this and performance profile this if fps drops are detected.
#define CALL_PLUGIN_CALLBACKS(callback, ...)      \
	for (auto& cb : !callback)                    \
		cb.Function()(__VA_ARGS__)                
