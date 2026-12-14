//=============================================================================//
//
// Purpose: plugin system that manages plugins!
// 
//-----------------------------------------------------------------------------
//
//=============================================================================//

#include "core/stdafx.h"
#include "tier0/commandline.h"
#include "tier2/fileutils.h"
#include "filesystem/filesystem.h"
#include "pluginsystem.h"
#include "engine/server/sv_main.h"
#include "modsystem.h"
#include "modplugin_file.h"

//-----------------------------------------------------------------------------
// Console variables
//-----------------------------------------------------------------------------
static ConVar pluginsystem_debug("pluginsystem_debug", "0", FCVAR_RELEASE, "Debug the pluginsystem");

//-----------------------------------------------------------------------------
// Purpose: initialize the plugin system
// Input  :
//-----------------------------------------------------------------------------
void CPluginSystem::Init()
{
    if (!lifecycle.BeginStartup()) return;
	if (CommandLine()->CheckParm("-pluginsystem_disable"))
		return;

	if (!FileSystem()->IsDirectory(PLUGIN_INSTALL_DIR, "GAME"))
		return; // No plugins to load.

	// plugin system initializes before the first Cbuf_Execute call, which
	// executes commands/convars over the command line. we check for an
	// explicit pluginsystem debug flag, and set the convar from here.
	if (CommandLine()->CheckParm("-pluginsystem_debug"))
		pluginsystem_debug.SetValue(true);

	CUtlVector< CUtlString > pluginPaths;
	AddFilesToList(pluginPaths, PLUGIN_INSTALL_DIR, "dll", "GAME");

	for (int i = 0; i < pluginPaths.Count(); ++i)
	{
		CUtlString& path = pluginPaths[i];
		bool addInstance = true;

		FOR_EACH_VEC(m_Instances, j)
		{
			const PluginInstance_t& instance = m_Instances[j];

			if (instance.path.IsEqual_CaseInsensitive(path.String()) == 0)
			{
				addInstance = false; // Already exists.
				break;
			}
		}

		if (addInstance)
		{
			const char* baseFileName = V_UnqualifiedFileName(path.String());
			m_Instances.AddToTail(PluginInstance_t(baseFileName, path.String()));
		}
	}

	FOR_EACH_VEC(m_Instances, i)
	{
		CPluginSystem::PluginInstance_t& inst = m_Instances[i];

		if (LoadInstance(inst))
		{
			if (pluginsystem_debug.GetBool())
				Msg(eDLL_T::ENGINE, "Loaded plugin: '%s'\n", inst.name.String());
		}
		else
			Error(eDLL_T::ENGINE, 0, "Failed loading plugin: '%s'\n", inst.name.String());
	}
}

void CPluginSystem::CaptureCreateCallbacks()
{
    m_ModStartup = true;
    m_CreatedCallbacks.clear();
    for (const auto& callback : !GetCreateCallbacks()) m_CreatedCallbacks.push_back(callback.Id());
}

void CPluginSystem::RunNewCreateCallbacks(CModAppSystemGroup* group)
{
    m_ModStartup = false;
    std::vector<CPluginCallback<OnCreateFn>> pending;
    for (const auto& callback : !GetCreateCallbacks())
        if (std::find(m_CreatedCallbacks.begin(), m_CreatedCallbacks.end(), callback.Id()) == m_CreatedCallbacks.end())
        {
            pending.push_back(callback);
            m_CreatedCallbacks.push_back(callback.Id());
        }
    for (const auto& callback : pending)
    {
        if (!callback || callback.Function()(group)) continue;
        const auto owner = callback.Owner();
        // A delegated helper's code address is never the mod identity.
        if (owner->mod.empty()) continue;
        const auto& mods = ModSystem()->GetModList();
        FOR_EACH_VEC(mods, m)
            if (owner->mod == mods[m]->id.String()) mods[m]->nativePluginsValid = false;
        FOR_EACH_VEC(m_Instances, p)
            if (m_Instances[p].owner == owner)
            {
                if (m_Instances[p].filePin) m_Instances[p].filePin->loaded = false;
                UnloadInstance(m_Instances[p]);
                break;
            }
        Warning(eDLL_T::ENGINE, "Native mod Create callback failed for '%s' (mod '%s'); required-mod compatibility will fail closed.\n", owner->name.c_str(), owner->mod.c_str());
    }
}

void CPluginSystem::LoadModPlugins()
{
    using namespace R5RModPlugin;
    struct Owner { CModSystem::ModInstance_t* mod; File* file; };
    std::vector<Owner> declared;
    std::map<std::string, Owner> names;
    const bool disabled = CommandLine()->CheckParm("-pluginsystem_disable") != nullptr;
    // Existing global instances reserve their basenames even if OnLoad failed.
    FOR_EACH_VEC(m_Instances, i)
        names.emplace(LowerName(m_Instances[i].name.String()), Owner{nullptr, nullptr});
    std::vector<std::shared_ptr<PhysicalIdentity>> globalIdentities;
    bool globalIdentitiesValid = true;
    FOR_EACH_VEC(m_Instances, i)
        if (m_Instances[i].owner && m_Instances[i].owner->main)
        {
            if (m_Instances[i].physical) globalIdentities.push_back(m_Instances[i].physical);
            else
            {
                globalIdentitiesValid = false;
                Warning(eDLL_T::ENGINE, "Cannot pin physical identity of mapped global plugin '%s'; native mod loading will fail closed.\n", m_Instances[i].name.String());
            }
        }
    const auto& mods = ModSystem()->GetModList(); // Startup-only; no other users yet.
    FOR_EACH_VEC(mods, m)
    {
        auto* mod = mods[m];
        if (!mod->IsEnabled()) continue;
        KeyValues* block = mod->settingsKV->FindKey("Plugins");
        if (!block) continue;
        struct Declaration { std::string name; uint8_t target; };
        std::vector<Declaration> enabled;
        for (KeyValues* key = block->GetFirstSubKey(); key; key = key->GetNextKey())
        {
            const bool structured = key->GetFirstSubKey() != nullptr;
            if (structured ? !key->GetBool("Enabled", true) : !key->GetBool()) continue;
            uint8_t target = TargetAll;
            if (structured && !ParseTarget(key->GetString("When", "ANY"), target))
            { mod->nativePluginsValid = false; continue; }
            if (enabled.size() == FileLimit || strnlen_s(key->GetName(), 128) >= 128 || !BareDllName(key->GetName()))
            { mod->nativePluginsValid = false; break; }
            enabled.push_back({key->GetName(), target});
        }
        std::sort(enabled.begin(), enabled.end(), [](const auto& a, const auto& b) { return LowerName(a.name) < LowerName(b.name); });
        char physicalRoot[MAX_OSPATH]{};
        if (!enabled.empty() && !FileSystem()->RelativePathToFullPath(mod->basePath.String(), "GAME", physicalRoot, sizeof(physicalRoot)))
            mod->nativePluginsValid = false;
        uint64_t total = 0;
        for (const auto& declaration : enabled)
        {
            const auto& name = declaration.name;
            auto descriptor = std::make_shared<File>(name, declaration.target);
            mod->nativePlugins.push_back(descriptor);
            File* file = descriptor.get();
            if (!file->Open(physicalRoot) || !FitsBudget(total, file->size))
            { mod->nativePluginsValid = false; continue; }
            total += file->size;
            Owner owner{mod, file};
            if (!globalIdentitiesValid) mod->nativePluginsValid = false;
            for (const auto& global : globalIdentities)
                if (global->Matches(file->canonical, file->volume, file->fileId))
                {
                    mod->nativePluginsValid = false;
                    Warning(eDLL_T::ENGINE, "Native mod plugin '%s' duplicates an already mapped global DLL (including hardlink aliases).\n", name.c_str());
                }
            const auto inserted = names.emplace(LowerName(name), owner);
            if (!inserted.second)
            {
                mod->nativePluginsValid = false;
                if (inserted.first->second.mod) inserted.first->second.mod->nativePluginsValid = false;
                Warning(eDLL_T::ENGINE, "Native mod plugin basename '%s' is duplicated (including global plugins); restart after removing the duplicate.\n", name.c_str());
            }
            for (const auto& other : declared)
                if (SamePath(file->canonical, other.file->canonical) ||
                    (file->volume == other.file->volume && file->fileId == other.file->fileId))
                { mod->nativePluginsValid = false; other.mod->nativePluginsValid = false; }
            declared.push_back(owner);
        }
        if (!mod->nativePluginsValid)
            Warning(eDLL_T::ENGINE, "Invalid native plugin declaration or physical file in mod '%s'; required-mod compatibility will fail closed.\n", mod->id.String());
    }
    if (disabled) return; // Declarations/bytes still fingerprint the disabled state.
    if (!m_ModStartup || m_HasModPlugins)
    {
        for (const auto& owner : declared) owner.mod->nativePluginsValid = false;
        if (!declared.empty())
            Warning(eDLL_T::ENGINE, "Native mod plugins can only be loaded on cold process startup; restart required.\n");
        return;
    }
    for (const auto& owner : declared)
    {
        if (!owner.mod->nativePluginsValid) continue;
        if (!owner.file->RunsOnHost(IsDedicated())) continue;
        // The absolute wide path is verified/pinned. The display path never
        // participates in DLL search, and DLL dependencies exclude CWD.
        const CUtlString display = owner.mod->basePath + "bin/" + owner.file->name.c_str();
        const int index = m_Instances.AddToTail(PluginInstance_t(owner.file->name.c_str(), display.String()));
        auto& instance = m_Instances[index];
        instance.modId = owner.mod->id;
        for (const auto& descriptor : owner.mod->nativePlugins)
            if (descriptor.get() == owner.file) instance.filePin = descriptor;
        m_HasModPlugins = true; // A native load attempt is never hot-retried.
        owner.file->loaded = LoadInstance(instance, owner.file->canonical.c_str());
        if (!owner.file->loaded)
        {
            owner.mod->nativePluginsValid = false;
            Warning(eDLL_T::ENGINE, "Failed loading native plugin '%s' for mod '%s'; full restart required.\n", instance.name.String(), owner.mod->id.String());
        }
        else
        {
            Msg(eDLL_T::ENGINE, "Loaded mod plugin '%s' for '%s'.\n", instance.name.String(), owner.mod->id.String());
        }
    }
}

//-----------------------------------------------------------------------------
// Purpose: shutdown the plugin system
// Input  :
//-----------------------------------------------------------------------------
void CPluginSystem::Shutdown()
{
    lifecycle.BeginShutdown();
    FOR_EACH_VEC_BACK(m_Instances, i)
    {
        auto& instance = m_Instances[i];
        if (!instance.owner || instance.owner->state != R5RPluginLifecycle::State::Active) continue;
        if (!UnloadInstance(instance))
            Warning(eDLL_T::ENGINE, "Plugin '%s' refused unload; its code/file pins remain until process exit.\n", instance.name.String());
    }
    ClearCallbacks();
    globalOwners.Clear();
    m_Instances.Purge();
    m_CreatedCallbacks.clear();
    m_ModStartup = false;
}

void CPluginSystem::RunDestroyCallbacks(CModAppSystemGroup* group, bool modOwned)
{
    for (const auto& callback : !GetDestroyCallbacks())
        if (callback && (!callback.Owner()->mod.empty()) == modOwned) callback.Function()(group);
}

void CPluginSystem::ShutdownModInstances()
{
    FOR_EACH_VEC_BACK(m_Instances, i)
        if (m_Instances[i].owner && !m_Instances[i].owner->mod.empty()
            && m_Instances[i].owner->state == R5RPluginLifecycle::State::Active)
            UnloadInstance(m_Instances[i]);
}

//-----------------------------------------------------------------------------
// Purpose: load a plugin instance
// Input  : pluginInst* -
// Output : bool
//-----------------------------------------------------------------------------
bool CPluginSystem::LoadInstance(PluginInstance_t& instance, const wchar_t* verifiedPath)
{
    if (instance.isLoaded || (instance.owner && instance.owner->state == R5RPluginLifecycle::State::Retained)) return false;
    instance.owner = lifecycle.NewOwner(instance.name.String(), instance.modId.String());
    instance.owner->filePin = instance.filePin;
    bool mappedIdentityValid = false;
    bool calledOnLoad = false;
    const bool loaded = lifecycle.Load(instance.owner,
        [&]() -> HMODULE {
            return verifiedPath ? LoadLibraryExW(verifiedPath, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS)
                : LoadLibraryA(instance.path.String());
        },
        [&](HMODULE module) {
            instance.moduleHandle = CModule(reinterpret_cast<QWORD>(module));
            instance.physical = R5RModPlugin::PhysicalIdentity::FromModule(module);
            if (verifiedPath)
                mappedIdentityValid = instance.filePin && instance.physical
                    && instance.physical->Matches(instance.filePin->canonical, instance.filePin->volume, instance.filePin->fileId);
            else
            {
                mappedIdentityValid = true; // Preserve existing global-load behavior.
                instance.owner->filePin = instance.physical;
                globalOwners.Publish(module, instance.owner);
            }
        },
        [&](HMODULE) {
            if (!mappedIdentityValid) return false;
            const auto onLoad = instance.moduleHandle.GetExportedSymbol("PluginInstance_OnLoad").RCast<PluginInstance_t::OnLoad>();
            if (!onLoad) return false;
            calledOnLoad = true;
            return onLoad(instance.name.String(), g_SDKDll.GetModuleName().c_str());
        },
        [&](HMODULE) {
            // A returned module with an unexpected physical identity was never
            // initialized by this transaction: do not invoke its OnUnload.
            if (!calledOnLoad) return false;
            const auto onUnload = instance.moduleHandle.GetExportedSymbol("PluginInstance_OnUnload").RCast<PluginInstance_t::OnUnload>();
            return onUnload && onUnload();
        },
        [&](R5RPluginLifecycle::OwnerId owner) { RemoveOwnerCallbacks(owner); });
    instance.isLoaded = loaded;
    if (!loaded) globalOwners.Remove(instance.owner->id);
    if (!loaded && instance.owner->state == R5RPluginLifecycle::State::Retired)
    {
        instance.owner.reset();
        instance.moduleHandle = CModule{};
        instance.physical.reset();
    }
    return loaded;
}

//-----------------------------------------------------------------------------
// Purpose: unload a plugin instance
// Input  : pluginInst* -
// Output : bool
//-----------------------------------------------------------------------------
bool CPluginSystem::UnloadInstance(PluginInstance_t& instance)
{
    if (!instance.owner || instance.owner->state != R5RPluginLifecycle::State::Active) return false;
    const auto owner = instance.owner;
    const bool unloaded = lifecycle.Unload(owner, [&]() {
        const auto onUnload = instance.moduleHandle.GetExportedSymbol("PluginInstance_OnUnload").RCast<PluginInstance_t::OnUnload>();
        return onUnload && onUnload();
    }, [&](R5RPluginLifecycle::OwnerId id) { RemoveOwnerCallbacks(id); });
    globalOwners.Remove(owner->id);
    instance.isLoaded = false;
    instance.owner.reset();
    instance.moduleHandle = CModule{};
    instance.physical.reset();
    return unloaded;
}

//-----------------------------------------------------------------------------
// Purpose: reload a plugin instance
// Input  : pluginInst* -
// Output : bool
//-----------------------------------------------------------------------------
bool CPluginSystem::ReloadInstance(PluginInstance_t& instance)
{
    if (!instance.modId.IsEmpty())
    {
        Warning(eDLL_T::ENGINE, "Native mod plugin reload requires a full process restart.\n");
        return false;
    }
    return UnloadInstance(instance) ? LoadInstance(instance) : false;
}

//-----------------------------------------------------------------------------
// Purpose: get all plugin instances
// Input  : 
// Output : CUtlVector<CPluginSystem::PluginInstance>&
//-----------------------------------------------------------------------------
CUtlVector<CPluginSystem::PluginInstance_t>& CPluginSystem::GetInstances()
{
	return m_Instances;
}

//-----------------------------------------------------------------------------
// Purpose: install plugin callback for function
// Input  : *help
//-----------------------------------------------------------------------------
void CPluginSystem::InstallCallback(PluginOperation_s* const pio)
{
#define ADD_PLUGIN_CALLBACK(fn, callback, function) callback.Add(CPluginCallback<fn>(reinterpret_cast<fn>(function), registration))
    if (!pio->function) return;
    const auto registration = lifecycle.Register(pio->function, CallbackOwner(pio->function));
    if (!registration)
    {
        Warning(eDLL_T::ENGINE, "Rejected plugin callback without an active load/dispatch owner.\n");
        return;
    }

	switch (pio->callbackId)
	{
	case PluginOperation_s::PluginCallback_e::CModAppSystemGroup_Create:
	{
		ADD_PLUGIN_CALLBACK(OnCreateFn, GetCreateCallbacks(), pio->function);
		break;
	}
	case PluginOperation_s::PluginCallback_e::CModAppSystemGroup_Destroy:
	{
		ADD_PLUGIN_CALLBACK(OnDestroyFn, GetDestroyCallbacks(), pio->function);
		break;
	}
	case PluginOperation_s::PluginCallback_e::CServer_ConnectClient:
	{
		ADD_PLUGIN_CALLBACK(OnConnectClientFn, GetConnectClientCallbacks(), pio->function);
		break;
	}
	case PluginOperation_s::PluginCallback_e::OnReceivedChatMessage:
	{
		ADD_PLUGIN_CALLBACK(OnChatMessageFn, GetChatMessageCallbacks(), pio->function);
		break;
	}
	case PluginOperation_s::PluginCallback_e::OnRegisterSharedScriptFunctions:
	{
		ADD_PLUGIN_CALLBACK(OnRegisterSharedScriptFunctionsFn, GetRegisterSharedScriptFuncsCallbacks(), pio->function);
		break;
	}
	case PluginOperation_s::PluginCallback_e::OnRegisterServerScriptFunctions:
	{
		ADD_PLUGIN_CALLBACK(OnRegisterServerScriptFunctionsFn, GetRegisterServerScriptFuncsCallbacks(), pio->function);
		break;
	}
	case PluginOperation_s::PluginCallback_e::OnRegisterClientScriptFunctions:
	{
		ADD_PLUGIN_CALLBACK(OnRegisterClientScriptFunctionsFn, GetRegisterClientScriptFuncsCallbacks(), pio->function);
		break;
	}
	case PluginOperation_s::PluginCallback_e::OnRegisterUIScriptFunctions:
	{
		ADD_PLUGIN_CALLBACK(OnRegisterUIScriptFunctionsFn, GetRegisterUIScriptFuncsCallbacks(), pio->function);
		break;
	}
	case PluginOperation_s::PluginCallback_e::CServer_RunFrame:
	{
		ADD_PLUGIN_CALLBACK(OnServerFrameFn, GetServerFrameCallbacks(), pio->function);
		break;
	}
	case PluginOperation_s::PluginCallback_e::OnRegisterWeaponClass:
		ADD_PLUGIN_CALLBACK(OnRegisterWeaponClassFn, GetRegisterWeaponClassCallbacks(), pio->function);
		break;
	case PluginOperation_s::PluginCallback_e::OnLevelShutdown:
		ADD_PLUGIN_CALLBACK(OnLevelShutdownFn, GetLevelShutdownCallbacks(), pio->function);
		break;
	case PluginOperation_s::PluginCallback_e::OnClientFrameStage:
		ADD_PLUGIN_CALLBACK(OnClientFrameStageFn, GetClientFrameStageCallbacks(), pio->function);
		break;
	case PluginOperation_s::PluginCallback_e::OnParticleSystemInit:
		ADD_PLUGIN_CALLBACK(OnParticleSystemInitFn, GetParticleSystemInitCallbacks(), pio->function);
		break;
	case PluginOperation_s::PluginCallback_e::OnRuiDraw:
		ADD_PLUGIN_CALLBACK(OnRuiDrawFn, GetRuiDrawCallbacks(), pio->function);
		break;
	default:
		Assert(0); // Unimplemented.
		break;
	}

#undef ADD_PLUGIN_CALLBACK
}

//-----------------------------------------------------------------------------
// Purpose: remove plugin callback for function
// Input  : *help
//-----------------------------------------------------------------------------
void CPluginSystem::RemoveCallback(PluginOperation_s* const pio)
{
#define REMOVE_PLUGIN_CALLBACK(fn, callback, function) callback.Remove(reinterpret_cast<fn>(function), owner->id)

	if (!pio->function)
		return;

    const auto owner = CallbackOwner(pio->function);
    if (!owner) return;

	switch (pio->callbackId)
	{
	case PluginOperation_s::PluginCallback_e::CModAppSystemGroup_Create:
	{
		REMOVE_PLUGIN_CALLBACK(OnCreateFn, GetCreateCallbacks(), pio->function);
		break;
	}
	case PluginOperation_s::PluginCallback_e::CModAppSystemGroup_Destroy:
	{
		REMOVE_PLUGIN_CALLBACK(OnDestroyFn, GetDestroyCallbacks(), pio->function);
		break;
	}
	case PluginOperation_s::PluginCallback_e::CServer_ConnectClient:
	{
		REMOVE_PLUGIN_CALLBACK(OnConnectClientFn, GetConnectClientCallbacks(), pio->function);
		break;
	}
	case PluginOperation_s::PluginCallback_e::OnReceivedChatMessage:
	{
		REMOVE_PLUGIN_CALLBACK(OnChatMessageFn, GetChatMessageCallbacks(), pio->function);
		break;
	}
	case PluginOperation_s::PluginCallback_e::OnRegisterSharedScriptFunctions:
	{
		REMOVE_PLUGIN_CALLBACK(OnRegisterSharedScriptFunctionsFn, GetRegisterSharedScriptFuncsCallbacks(), pio->function);
		break;
	}
	case PluginOperation_s::PluginCallback_e::OnRegisterServerScriptFunctions:
	{
		REMOVE_PLUGIN_CALLBACK(OnRegisterServerScriptFunctionsFn, GetRegisterServerScriptFuncsCallbacks(), pio->function);
		break;
	}
	case PluginOperation_s::PluginCallback_e::OnRegisterClientScriptFunctions:
	{
		REMOVE_PLUGIN_CALLBACK(OnRegisterClientScriptFunctionsFn, GetRegisterClientScriptFuncsCallbacks(), pio->function);
		break;
	}
	case PluginOperation_s::PluginCallback_e::OnRegisterUIScriptFunctions:
	{
		REMOVE_PLUGIN_CALLBACK(OnRegisterUIScriptFunctionsFn, GetRegisterUIScriptFuncsCallbacks(), pio->function);
		break;
	}
	case PluginOperation_s::PluginCallback_e::CServer_RunFrame:
	{
		REMOVE_PLUGIN_CALLBACK(OnServerFrameFn, GetServerFrameCallbacks(), pio->function);
		break;
	}
	case PluginOperation_s::PluginCallback_e::OnRegisterWeaponClass:
		REMOVE_PLUGIN_CALLBACK(OnRegisterWeaponClassFn, GetRegisterWeaponClassCallbacks(), pio->function);
		break;
	case PluginOperation_s::PluginCallback_e::OnLevelShutdown:
		REMOVE_PLUGIN_CALLBACK(OnLevelShutdownFn, GetLevelShutdownCallbacks(), pio->function);
		break;
	case PluginOperation_s::PluginCallback_e::OnClientFrameStage:
		REMOVE_PLUGIN_CALLBACK(OnClientFrameStageFn, GetClientFrameStageCallbacks(), pio->function);
		break;
	case PluginOperation_s::PluginCallback_e::OnParticleSystemInit:
		REMOVE_PLUGIN_CALLBACK(OnParticleSystemInitFn, GetParticleSystemInitCallbacks(), pio->function);
		break;
	case PluginOperation_s::PluginCallback_e::OnRuiDraw:
		REMOVE_PLUGIN_CALLBACK(OnRuiDrawFn, GetRuiDrawCallbacks(), pio->function);
		break;
	default:
		Assert(0); // Unimplemented.
		break;
	}

#undef REMOVE_PLUGIN_CALLBACK
}

R5RPluginLifecycle::OwnerPtr CPluginSystem::CallbackOwner(const void* function)
{
    return lifecycle.ResolveCallbackOwner(function, globalOwners);
}

void CPluginSystem::RemoveOwnerCallbacks(R5RPluginLifecycle::OwnerId owner)
{
    GetCreateCallbacks().RemoveOwner(owner); GetDestroyCallbacks().RemoveOwner(owner);
    GetConnectClientCallbacks().RemoveOwner(owner); GetChatMessageCallbacks().RemoveOwner(owner);
    GetRegisterSharedScriptFuncsCallbacks().RemoveOwner(owner); GetRegisterServerScriptFuncsCallbacks().RemoveOwner(owner);
    GetRegisterClientScriptFuncsCallbacks().RemoveOwner(owner); GetRegisterUIScriptFuncsCallbacks().RemoveOwner(owner);
    GetServerFrameCallbacks().RemoveOwner(owner);
    GetRegisterWeaponClassCallbacks().RemoveOwner(owner);
    GetLevelShutdownCallbacks().RemoveOwner(owner);
    GetClientFrameStageCallbacks().RemoveOwner(owner);
    GetParticleSystemInitCallbacks().RemoveOwner(owner);
    GetRuiDrawCallbacks().RemoveOwner(owner);
}

void CPluginSystem::WeaponClassReady(ScriptClassDescriptor_t* descriptor, bool server)
{
    if (!descriptor || m_WeaponClasses[server]) return;
    m_WeaponClasses[server] = descriptor;
    if (m_PluginsCreated)
        CALL_PLUGIN_CALLBACKS(GetRegisterWeaponClassCallbacks(), descriptor, server);
}

void CPluginSystem::FinishStartup()
{
    // Replay an early descriptor only after the callbacks have active owners.
    if (m_PluginsCreated) return;
    m_PluginsCreated = true;
    for (int i = 0; i != 2; ++i)
        if (m_WeaponClasses[i])
            CALL_PLUGIN_CALLBACKS(GetRegisterWeaponClassCallbacks(), m_WeaponClasses[i], i != 0);
}

void CPluginSystem::ClearCallbacks()
{
    GetCreateCallbacks().Clear(); GetDestroyCallbacks().Clear();
    GetConnectClientCallbacks().Clear(); GetChatMessageCallbacks().Clear();
    GetRegisterSharedScriptFuncsCallbacks().Clear(); GetRegisterServerScriptFuncsCallbacks().Clear();
    GetRegisterClientScriptFuncsCallbacks().Clear(); GetRegisterUIScriptFuncsCallbacks().Clear();
    GetServerFrameCallbacks().Clear();
    GetRegisterWeaponClassCallbacks().Clear();
    GetLevelShutdownCallbacks().Clear();
    GetClientFrameStageCallbacks().Clear();
    GetParticleSystemInitCallbacks().Clear();
    GetRuiDrawCallbacks().Clear();
}

//-----------------------------------------------------------------------------
// Purpose: 
// Input  : *pio
// Output : void*
//-----------------------------------------------------------------------------
void* CPluginSystem::RunOperation(PluginOperation_s* const pio)
{
	switch (pio->commandId)
	{
	case PluginOperation_s::PluginCommand_e::PLUGIN_INSTALL_CALLBACK:
	{
		InstallCallback(pio);
		break;
	}
	case PluginOperation_s::PluginCommand_e::PLUGIN_REMOVE_CALLBACK:
	{
		RemoveCallback(pio);
		break;
	}
	default:
		Assert(0); // Unimplemented.
		break;
	}

	return nullptr;
}

//-----------------------------------------------------------------------------
// NOTE: these should only be used from within plugins!
//-----------------------------------------------------------------------------
void CPluginSystem::CoreMsgV(LogType_t logType, LogLevel_t logLevel, eDLL_T context,
	const char* pszLogger, const char* pszFormat, va_list args, const UINT exitCode, const char* pszUptimeOverride)
{
	// Prepend the plugin name.
	const QWORD returnAddress = (QWORD)_ReturnAddress();
    const auto owner = lifecycle.ResolveCallbackOwner(reinterpret_cast<const void*>(returnAddress), globalOwners);
    const char* const pluginName = owner ? owner->name.c_str() : "UNKNOWN PLUGIN";

	const string formatted = FormatV(pszFormat, args);
	CoreMsg(logType, logLevel, context, exitCode, pszLogger, "[%s] %s", pluginName, formatted.c_str());
}

CPluginSystem g_PluginSystem;
