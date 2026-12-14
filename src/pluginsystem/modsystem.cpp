//=============================================================================//
//
// Purpose: Manage loading mods
//
//-----------------------------------------------------------------------------
//
//=============================================================================//

#include "core/stdafx.h"
#include "tier0/commandline.h"
#include "tier1/cvar.h"
#include "tier2/fileutils.h"
#include "engine/host.h"
#include "engine/server/sv_main.h"
#include "engine/cmodel_bsp.h"
#include "rtech/rson.h"
#include "rtech/playlists/playlists.h"
#include "localize/localize.h"
#include "modsystem.h"
#include "pluginsystem.h"
#include "modplugin_file.h"
#include "characterpak.h"
#include "rtech/pak/pakdecode.h"
#include "rtech/pak/paktools.h"

static bool ModSystem_ReadText(const char* path, std::string& text);
static KeyValues* ModSystem_LoadSettings(const char* path);
#include "mbedtls/include/mbedtls/sha256.h"

// NOTE: code using this should be development only; if the convars are used by
// VGUI (i.e. attached to a slider or button), and we free them, but no longer
// add them back in, the VGUI system will crash. This is therefore considered
// an advanced function -- Possible fix: shutdown VGUI, reload mods, init VGUI?
// Currently we shutdown the mod system, init it again and then shutdown VGUI
// and all other systems.
static void ModSystem_Reload_f()
{
    if (PluginSystem()->HasModPlugins())
    {
        Warning(eDLL_T::ENGINE, "Native mod plugins require a full process restart; mod reload was refused.\n");
        return;
    }

	if (!ModSystem()->CanReload())
	{
		Warning(eDLL_T::ENGINE, "Character mods reserve persistence entries at startup. Restart the game to reload mods.\n");
		return;
	}
	ModSystem()->Shutdown();
	ModSystem()->Init();

	Mod_InitiateUserLevelModPaksReprocess(); // Make sure our level mod rpaks reload.
	Host_ReparseAllScripts(); // Reparse every script of the game.
}

static void ModSystem_EnableChanged_f(IConVar* var, const char* pOldValue, float flOldValue, ChangeUserData_t pUserData)
{
	NOTE_UNUSED(flOldValue);
	NOTE_UNUSED(pUserData);
	static bool restoringValue = false;
	if (restoringValue)
		return;
    if (PluginSystem()->HasModPlugins())
    {
        const CUtlString previous(pOldValue);
        restoringValue = true;
        var->SetValue(previous.String());
        restoringValue = false;
        Warning(eDLL_T::ENGINE, "Changing modsystem_enable with native mod plugins requires a full process restart.\n");
        return;
    }

	if (!ModSystem()->CanReload())
	{
		restoringValue = true;
		var->SetValue(pOldValue);
		restoringValue = false;
		Warning(eDLL_T::ENGINE, "Restart with -modsystem_disable to disable character mods; their persistence entries are retained.\n");
		return;
	}
	ModSystem_Reload_f();
}

//-----------------------------------------------------------------------------
// Console variables
//-----------------------------------------------------------------------------
static ConVar modsystem_enable("modsystem_enable", "1", FCVAR_DEVELOPMENTONLY, "Enable the modsystem", ModSystem_EnableChanged_f);
static ConVar modsystem_debug("modsystem_debug", "0", FCVAR_RELEASE, "Debug the modsystem");
static ConVar sv_require_matching_mods("sv_require_matching_mods", "1", FCVAR_RELEASE,
	"Require matching mod IDs, versions and script content before sign-on");
#ifndef DEDICATED
static ConVar cl_mod_manifest_fingerprint(MOD_MANIFEST_FINGERPRINT_CVAR_NAME, "",
	FCVAR_USERINFO | FCVAR_DONTRECORD | FCVAR_PLATFORM_SYSTEM,
	"Fingerprint of required mod IDs, versions and script content");
#endif

//-----------------------------------------------------------------------------
// Purpose: returns the mod state as string
//-----------------------------------------------------------------------------
static const char* ModSystem_StateToString(const CModSystem::eModState state)
{
	switch (state)
	{
	case CModSystem::eModState::UNLOADED: return "unloaded";
	case CModSystem::eModState::LOADING: return "loading";
	case CModSystem::eModState::LOADED: return "loaded";
	case CModSystem::eModState::DISABLED: return "disabled";
	case CModSystem::eModState::ENABLED: return "enabled";
	default: Assert(0); return "unknown";
	}
}

static void ModSystem_List_f()
{
	if (!ModSystem()->IsEnabled())
	{
		Msg(eDLL_T::ENGINE, "*** modsystem is disabled ***\n");
		return;
	}

	Msg(eDLL_T::ENGINE, "*** loaded mods ***\n");
	Msg(eDLL_T::ENGINE, "-------------------------------------------------------------------------------\n");
	ModSystem()->LockModList();

	FOR_EACH_VEC(ModSystem()->GetModList(), i)
	{
		const CModSystem::ModInstance_t* const mod = ModSystem()->GetModList()[i];

		Msg(eDLL_T::ENGINE, "author: %s\n", mod->author.String());
		Msg(eDLL_T::ENGINE, "name: %s\n", mod->name.String());
		Msg(eDLL_T::ENGINE, "id: %s\n", mod->id.String());
		Msg(eDLL_T::ENGINE, "description: %s\n", mod->description.String());
		Msg(eDLL_T::ENGINE, "version: %s\n", mod->version.String());
		Msg(eDLL_T::ENGINE, "path: %s\n", mod->basePath.String());
		Msg(eDLL_T::ENGINE, "state: %s\n", ModSystem_StateToString(mod->state));
		Msg(eDLL_T::ENGINE, "-------------------------------------------------------------------------------\n");
	}

	ModSystem()->UnlockModList();
}

//-----------------------------------------------------------------------------
// Console commands
//-----------------------------------------------------------------------------
static ConCommand modsystem_reload("modsystem_reload", ModSystem_Reload_f, "Reload the modsystem", FCVAR_DEVELOPMENTONLY);
static ConCommand modsystem_list("modsystem_list", ModSystem_List_f, "Show list of mods", FCVAR_RELEASE);
static void ModSystem_Manifest_f() { ModSystem()->PrintCompatibility(); }
static ConCommand modsystem_manifest("modsystem_manifest", ModSystem_Manifest_f,
	"Show required mods and their script compatibility fingerprint", FCVAR_RELEASE);

static unsigned int ModSystem_HashModId(const CUtlString& s)
{
	return HashStringCaseless(s.String());
}

//-----------------------------------------------------------------------------
// Purpose: 
//-----------------------------------------------------------------------------
CModSystem::CModSystem()
	: m_ModIdHashMap(MAX_MODS_TO_LOAD, 0, 0, UtlStringCompareFunc, ModSystem_HashModId)
{
}

//-----------------------------------------------------------------------------
// Purpose: 
//-----------------------------------------------------------------------------
CModSystem::~CModSystem()
{
	Shutdown();
}

//-----------------------------------------------------------------------------
// Purpose: initialize the mod system
// Input  :
//-----------------------------------------------------------------------------
void CModSystem::Init(bool deferCompatibility)
{
	m_CompatibilityDigest.Clear();
	m_RequiredMods.Clear();
	m_RequiredModCount = 0;
	m_CompatibilityValid = false;
	// The compatibility fingerprint is defined even when there are no mods to load.
	if (CommandLine()->CheckParm("-modsystem_disable") ||
		!modsystem_enable.GetBool() ||
		!FileSystem()->IsDirectory(MOD_BASE_DIRECTORY, "GAME"))
	{
		PrepareCharacterPersistence();
		if (!deferCompatibility) RefreshCompatibility();
		return;
	}

	// mod system initializes before the first Cbuf_Execute call, which
	// executes commands/convars over the command line. we check for an
	// explicit modsystem debug flag, and set the convar from here.
	if (CommandLine()->CheckParm("-modsystem_debug"))
		modsystem_debug.SetValue(true);

	CUtlVector<CUtlString> modFileList;
	RecursiveFindFilesMatchingName(modFileList,
		MOD_BASE_DIRECTORY, MOD_SETTINGS_FILE, "GAME", '/');

	LockModList();

	FOR_EACH_VEC(modFileList, i)
	{
		if (i == MAX_MODS_TO_LOAD)
		{
			Error(eDLL_T::ENGINE, NO_ERROR, "Exceeded MAX_MODS_TO_LOAD; only %d out of %d mods are loaded.\n",
				MAX_MODS_TO_LOAD, modFileList.Count());
			break;
		}

		// allocate dynamically, so less memory/resources are required when
		// the vector has to grow and reallocate everything. we also got
		// a vector member in the modinstance struct, which would ultimately
		// lead into each item getting copy constructed into the mod list
		// by the 'move' constructor (CUtlVector also doesn't support being
		// nested unless its a pointer).
		CModSystem::ModInstance_t* mod = 
			new CModSystem::ModInstance_t(this, modFileList.Element(i).DirName());

		if (!mod->IsLoaded())
		{
			delete mod;
			continue;
		}

		// The mod ID gets normalized here ('SDK.BaseMod' gets turned into
		// 'SDK_BaseMod'. This ensures that we can generate unique script code
		// callbacks and anything else that might be of interest in the future.
		bool didInsert; // Mod ID's must be unique!
		const UtlHashHandle_t idHandle = m_ModIdHashMap.Insert(mod->id.Replace('.', '_'), &didInsert);

		if (!didInsert)
		{
			Error(eDLL_T::ENGINE, NO_ERROR,
				"Mod \"%s\" has ID \"%s\" that was already used by another mod; skipping...\n",
				mod->name.String(), mod->id.String());

			delete mod;
			continue;
		}

		mod->idHashHandle = idHandle;
		m_ModList.AddToTail(mod);
	}

	// All script compilation and PreInit callbacks use this order, including
	// damage-source registration. Directory enumeration order is not a contract.
	m_ModList.SortPredicate([](const ModInstance_t* a, const ModInstance_t* b) {
		return V_stricmp(a->id.String(), b->id.String()) < 0;
	});
	UpdateModStatusList();
	PrepareCharacterPersistence();
	UnlockModList();
    // Native OnLoad may register SDK callbacks; never invoke it while holding
    // the mod-list lock. Persistence metadata is ready before native loading.
    PluginSystem()->LoadModPlugins();
    if (!deferCompatibility) RefreshCompatibility();
}

void CModSystem::RefreshCompatibility()
{
    BuildCompatibility();
    PublishClientCompatibility();
}

void CModSystem::BuildCompatibility()
{
	AUTO_LOCK(m_ModListMutex);
	m_CompatibilityValid = false;
	m_RequiredModCount = 0;
	m_RequiredMods.Clear();
	mbedtls_sha256_context hash;
	mbedtls_sha256_init(&hash);
	bool valid = mbedtls_sha256_starts(&hash, 0) == 0;
	auto appendFingerprintBytes = [&](const void* bytes, size_t count) {
		if (valid && mbedtls_sha256_update(&hash, static_cast<const unsigned char*>(bytes), count))
			valid = false;
	};
	auto appendFingerprintString = [&](const char* value) { appendFingerprintBytes(value, strlen(value) + 1); };
	appendFingerprintString("R5R-mod-manifest-v1");
	// Disabled installed character mods also reserve schema entries. Include
	// the exact generated layout, rather than only enabled mods' script files.
	if (m_CharacterPersistenceReady)
	{
		appendFingerprintString("character-pdef-v1");
		const uint64_t length = m_CharacterPdefCache.content.size();
		appendFingerprintBytes(&length, sizeof(length));
		appendFingerprintBytes(m_CharacterPdefCache.content.data(), length);
	}
	FOR_EACH_VEC(m_ModList, i)
	{
		const ModInstance_t* mod = m_ModList[i];
		if (!IsEnabled() || !mod->IsEnabled() || !mod->settingsKV->GetBool("RequiredOnClient", true))
			continue;
		++m_RequiredModCount;
		if (!m_RequiredMods.IsEmpty()) m_RequiredMods += ", ";
		m_RequiredMods += mod->id + "@" + mod->version;
		appendFingerprintString(mod->id.String());
		appendFingerprintString(mod->version.String());
		CUtlVector<CUtlString> files;
		const CUtlString scriptRoot = mod->basePath + "scripts";
		RecursiveFindFilesMatchingName(files, scriptRoot.String(), "*", "GAME", '/');
		files.SortPredicate([](const CUtlString& a, const CUtlString& b) { return V_stricmp(a.String(), b.String()) < 0; });
		if (files.Count() > 4096) valid = false;
		size_t total = 0;
		FOR_EACH_VEC(files, f)
		{
			if (!valid) break;
			const char* path = files[f].String();
			// The legacy recursive finder includes '.' and '..' for a '*' mask.
			if (FileSystem()->IsDirectory(path, "GAME")) continue;
			const ssize_t size = FileSystem()->FSize(path, "GAME");
			if (size < 0 || size > 64 * 1024 * 1024 || total + size > 64 * 1024 * 1024)
			{
				Warning(eDLL_T::ENGINE, "Cannot fingerprint mod file '%s': invalid size or content limit.\n", path);
				valid = false; break;
			}
			total += size;
			CUtlBuffer buffer;
			if (!FileSystem()->ReadFile(path, "GAME", buffer, size + 1) || buffer.TellPut() != size)
			{
				Warning(eDLL_T::ENGINE, "Cannot fingerprint mod file '%s': read failed.\n", path);
				valid = false; break;
			}
			// Folder names are local installation details; hash paths within the mod.
			CUtlString relative = path + mod->basePath.Length();
			relative.ToLower();
			appendFingerprintString(relative.String());
			const uint64_t length = static_cast<uint64_t>(size);
			appendFingerprintBytes(&length, sizeof(length));
			appendFingerprintBytes(buffer.Base(), size);
		}
        if (!mod->nativePluginsValid || files.Count() + mod->nativePlugins.size() > R5RModPlugin::FileLimit)
            valid = false;
        if (mod->nativePlugins.size())
        {
            appendFingerprintString("native-plugins-v2");
            const bool disabled = CommandLine()->CheckParm("-pluginsystem_disable") != nullptr;
            appendFingerprintString(disabled ? "disabled" : "enabled");
            for (size_t p = 0; p < mod->nativePlugins.size(); ++p)
            {
                const R5RModPlugin::File* plugin = mod->nativePlugins[p].get();
                if (!valid || (!disabled && plugin->RunsOnHost(IsDedicated()) && !plugin->loaded) ||
                    !R5RModPlugin::FitsBudget(total, plugin->size))
                { valid = false; break; }
                // Hash the same pinned physical bytes used by LoadLibraryEx,
                // not a search-path alias or a later replacement on disk.
                uint64_t nativeTotal = total;
                if (!plugin->Fingerprint([&](const void* bytes, size_t count) { appendFingerprintBytes(bytes, count); return valid; }, nativeTotal))
                    valid = false;
                total = static_cast<size_t>(nativeTotal);
            }
        }
	}
	unsigned char digest[32]{};
	if (valid) valid = mbedtls_sha256_finish(&hash, digest) == 0;
	mbedtls_sha256_free(&hash);
	if (!valid)
	{
		m_CompatibilityDigest.Clear();
		Warning(eDLL_T::ENGINE, "Failed to fingerprint required mod scripts/native plugins; network joins will be refused.\n");
		return;
	}
	char hex[65]{};
	for (size_t i = 0; i < sizeof(digest); ++i)
		V_snprintf(hex + i * 2, 3, "%02x", digest[i]);
	m_CompatibilityDigest = hex;
	m_CompatibilityValid = true;
}

void CModSystem::PublishClientCompatibility() const
{
	AUTO_LOCK(m_ModListMutex);
#ifndef DEDICATED
	cl_mod_manifest_fingerprint.SetValue(m_CompatibilityValid ? m_CompatibilityDigest.String() : "invalid");
#endif
}

bool CModSystem::CheckClientCompatibility(const char* digest, char* reason, const int reasonSize) const
{
	AUTO_LOCK(m_ModListMutex);
	if (!sv_require_matching_mods.GetBool()) return true;
	if (!m_CompatibilityValid)
	{
		V_snprintf(reason, reasonSize, "The server cannot verify required mod scripts. Contact the server owner.");
		return false;
	}
	// Preserve base-game connections from old clients on a server with no mods.
	if (m_RequiredModCount == 0 && !m_CharacterPersistenceReady && (!digest || !*digest)) return true;
	// The server fingerprint is already in canonical lowercase hexadecimal.
	if (digest && strcmp(digest, m_CompatibilityDigest.String()) == 0)
		return true;
	V_snprintf(reason, reasonSize, "Required mod script manifests differ. Install matching mods and scripts, then restart. Server requires: %s",
		m_RequiredModCount ? m_RequiredMods.String() : "none (disable gameplay mods)");
	return false;
}

void CModSystem::PrintCompatibility() const
{
	AUTO_LOCK(m_ModListMutex);
	Msg(eDLL_T::ENGINE, "Required mods: %s\nScript fingerprint: %s\n",
		m_RequiredModCount ? m_RequiredMods.String() : "none",
		m_CompatibilityValid ? m_CompatibilityDigest.String() : "unavailable");
}

//-----------------------------------------------------------------------------
// Purpose: shutdown the mod system
// Input  :
//-----------------------------------------------------------------------------
void CModSystem::Shutdown()
{
	AUTO_LOCK(m_ModListMutex);
	m_CharacterPdefCache.Clear();
	m_CharacterPersistenceReady = false;
	m_CompatibilityValid = false;
	m_CompatibilityDigest.Clear();
	m_ModList.PurgeAndDeleteElements(); // clear all allocated mod instances.
	m_ModIdHashMap.Purge();
}

//-----------------------------------------------------------------------------
// Purpose: returns whether the mod system is enabled
//-----------------------------------------------------------------------------
bool CModSystem::IsEnabled() const
{
	return modsystem_enable.GetBool();
}

static bool ModSystem_HasCharacterPersistence()
{
	KeyValues* const list = FileSystem()->LoadKeyValues(IFileSystem::TYPE_COMMON, MOD_STATUS_LIST_FILE, "GAME");
	if (list)
	{
		const bool legacy = list->FindKey(ModCharacters::PERSISTENCE_KEY) != nullptr;
		list->DeleteThis();
		if (legacy) return true;
	}
	CUtlVector<CUtlString> files;
	if (FileSystem()->IsDirectory(MOD_BASE_DIRECTORY, "GAME"))
		RecursiveFindFilesMatchingName(files, MOD_BASE_DIRECTORY, MOD_SETTINGS_FILE, "GAME", '/');
	FOR_EACH_VEC(files, i)
	{
		std::unique_ptr<KeyValues> settings(ModSystem_LoadSettings(files[i].String()));
		if (settings && settings->FindKey(ModCharacters::PERSISTENCE_KEY)) return true;
	}
	return false;
}

bool CModSystem::CanReload()
{
	AUTO_LOCK(m_ModListMutex);
	if (m_CharacterRegistryActive || ModSystem_HasCharacterPersistence())
		return false;
	if (!FileSystem()->IsDirectory(MOD_BASE_DIRECTORY, "GAME"))
		return true;
	// Include newly installed character mods which weren't present at startup.
	CUtlVector<CUtlString> files;
	RecursiveFindFilesMatchingName(files, MOD_BASE_DIRECTORY, MOD_SETTINGS_FILE, "GAME", '/');
	FOR_EACH_VEC(files, i)
	{
		KeyValues* const settings = ModSystem_LoadSettings(files[i].String());
		if (!settings)
			continue;
		const bool hasCharacters = settings->FindKey("CustomCharacters") != nullptr;
		settings->DeleteThis();
		if (hasCharacters)
			return false;
	}
	return true;
}

std::vector<ModCharacters::Definition> CModSystem::GetCustomCharacters()
{
	AUTO_LOCK(m_ModListMutex);
	std::vector<ModCharacters::Definition> result;
	if (!IsEnabled() || !m_CharacterPersistenceReady)
		return result;
	std::string error;
	// Keep the persistence reservation across playlist changes. Only expose
	// runtime flavors when the owning mod supplies its packs for this match.
	const char* const playlist = v_Playlists_GetCurrent ? v_Playlists_GetCurrent() : nullptr;
	FOR_EACH_VEC(m_ModList, i)
	{
		const ModInstance_t* const mod = m_ModList[i];
		if (!mod->IsEnabled() || mod->customCharacters.empty() || !mod->ShouldLoadPaks(playlist ? playlist : ""))
			continue;
		for (const ModCharacters::Definition& definition : mod->customCharacters)
			ModCharacters::AddDefinition(result, definition, error); // Already validated at startup.
	}
	std::sort(result.begin(), result.end(), [](const ModCharacters::Definition& a, const ModCharacters::Definition& b) {
		return a.guid < b.guid;
	});
	return result;
}

static bool ModSystem_ReadText(const char* const path, std::string& text)
{
	CUtlBuffer buffer(ssize_t(0), 0, 0);
	if (!FileSystem()->ReadFile(path, "GAME", buffer))
		return false;
	text.assign(static_cast<const char*>(buffer.PeekGet()), static_cast<size_t>(buffer.GetBytesRemaining()));
	return true;
}

bool CModSystem::GetCachedCharacterPdef(const char* path, std::string& text)
{
	AUTO_LOCK(m_ModListMutex);
	if (!m_CharacterPersistenceReady || !m_CharacterPdefCache.Matches(path))
		return false;
	text = m_CharacterPdefCache.content;
	return true;
}

static KeyValues* ModSystem_LoadSettings(const char* const path)
{
	std::string source, normalized, error;
	if (!ModSystem_ReadText(path, source))
		return nullptr;
	if (!ModCharacters::NormalizeCharacterList(source, normalized, error))
	{
		Warning(eDLL_T::ENGINE, "Mod settings '%s': %s.\n", path, error.c_str());
		return nullptr;
	}
	KeyValues* const settings = new KeyValues("mod");
	if (!settings->LoadFromBuffer(path, normalized.c_str(), FileSystem(), "GAME"))
	{
		settings->DeleteThis();
		return nullptr;
	}
	return settings;
}

static bool ModSystem_WriteText(const char* const path, const std::string& text)
{
	// Commit a complete, verified temporary file so an interrupted write cannot
	// truncate the registry and lose previously reserved persistence indexes.
	const CUtlString temporaryPath = CUtlString(path) + ".tmp";
	CUtlBuffer buffer(ssize_t(0), 0, 0);
	buffer.Put(text.data(), static_cast<ssize_t>(text.size()));
	if (!FileSystem()->WriteFile(temporaryPath.String(), "GAME", buffer))
		return false;
	std::string written;
	if (!ModSystem_ReadText(temporaryPath.String(), written) || written != text)
		return false;
	char fullTemporaryPath[MAX_OSPATH];
	if (!FileSystem()->RelativePathToFullPath(temporaryPath.String(), "GAME", fullTemporaryPath, sizeof(fullTemporaryPath)))
		return false;
	const std::string temporary = fullTemporaryPath;
	const std::string destination = temporary.substr(0, temporary.size() - 4);
	return MoveFileExA(temporary.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

static bool ModSystem_ReadPakSettings(const char* const path,
	std::vector<std::pair<uint64_t, uint32_t>>& ids, std::string& error)
{
	CUtlBuffer input(ssize_t(0), 0, 0);
	if (!FileSystem()->ReadFile(path, "GAME", input) || input.GetBytesRemaining() < sizeof(PakFileHeader_s))
		return ModCharacters::Fail(error, "could not read RPak header");
	uint8_t* const bytes = const_cast<uint8_t*>(static_cast<const uint8_t*>(input.PeekGet()));
	const size_t size = static_cast<size_t>(input.GetBytesRemaining());
	PakFileHeader_s header;
	memcpy(&header, bytes, sizeof(header));
	if (header.magic != PAK_HEADER_MAGIC || header.version != PAK_HEADER_VERSION ||
		header.compressedSize != size || header.decompressedSize < sizeof(header) ||
		header.decompressedSize > 2ULL * 1024 * 1024 * 1024 || (header.flags & PAK_HEADER_FLAGS_OODLE_ENCODED))
		return ModCharacters::Fail(error, "invalid, unsupported or oversized RPak header");
	const PakDecodeMode_e mode = header.GetCompressionMode();
	if (mode == PakDecodeMode_e::MODE_DISABLED)
	{
		if (header.decompressedSize != size)
			return ModCharacters::Fail(error, "decoded RPak size does not match its header");
		return ModCharacters::ReadPackedSettingsIds(bytes, size, ids, error);
	}
	std::vector<uint8_t> decoded(static_cast<size_t>(header.decompressedSize));
	if (!Pak_BufferToBufferDecode(bytes, decoded.data(), size, mode))
		return ModCharacters::Fail(error, "could not decode RPak settings metadata");
	return ModCharacters::ReadPackedSettingsIds(decoded.data(), decoded.size(), ids, error);
}

static bool ModSystem_ResolveCharacterIds(CModSystem::ModInstance_t* const mod, std::string& error)
{
	if (mod->customCharacters.empty())
		return true;
	// Prefer packs named after the declared characters, then the mod's other
	// packs. This avoids decoding unrelated large map packs during startup.
	std::vector<std::string> candidates;
	auto addCandidate = [&candidates](const std::string& path) {
		if (std::find(candidates.begin(), candidates.end(), path) == candidates.end() &&
			FileSystem()->FileExists(path.c_str(), "GAME"))
			candidates.push_back(path);
	};
	// pluginsystem is one shared static library, not a DEDICATED compilation.
	// Use the engine's resolved runtime flag so a server-only install works.
	const std::string rootPakDirectory = IsDedicated() ? "paks/Win64_server/" : "paks/Win64/";
	const std::string pakDirectory = std::string(mod->basePath.String()) + rootPakDirectory;
	for (const ModCharacters::Definition& definition : mod->customCharacters)
		addCandidate(pakDirectory + definition.asset.substr(definition.asset.find_last_of('/') + 1));
	FileFindHandle_t handle;
	const char* file = FileSystem()->FindFirstEx((pakDirectory + "*.rpak").c_str(), "GAME", &handle);
	std::vector<std::string> otherPaks;
	while (file)
	{
		otherPaks.push_back(pakDirectory + file);
		file = FileSystem()->FindNext(handle);
	}
	FileSystem()->FindClose(handle);
	std::sort(otherPaks.begin(), otherPaks.end());
	for (const std::string& path : otherPaks)
		addCandidate(path);
	for (const ModCharacters::Definition& definition : mod->customCharacters)
		addCandidate(rootPakDirectory + definition.asset.substr(definition.asset.find_last_of('/') + 1));
	addCandidate(rootPakDirectory + "common_sdk.rpak");
	addCandidate(rootPakDirectory + "common.rpak");

	std::string lastError;
	for (const std::string& path : candidates)
	{
		std::vector<std::pair<uint64_t, uint32_t>> ids;
		if (!ModSystem_ReadPakSettings(path.c_str(), ids, lastError))
			continue;
		for (ModCharacters::Definition& definition : mod->customCharacters)
		{
			if (definition.guid)
				continue;
			const uint64_t assetGuid = Pak_StringToGuid(definition.asset.c_str());
			for (const auto& id : ids)
			{
				if (id.first != assetGuid)
					continue;
				if (!id.second || id.second > 0x7fffffffU)
					return ModCharacters::Fail(error, "character settings has no valid ItemFlavor uniqueId: " + definition.asset);
				definition.guid = id.second;
				break;
			}
		}
		if (std::all_of(mod->customCharacters.begin(), mod->customCharacters.end(),
			[](const ModCharacters::Definition& definition) { return definition.guid != 0; }))
			return true;
	}
	for (const ModCharacters::Definition& definition : mod->customCharacters)
		if (!definition.guid)
			return ModCharacters::Fail(error, "could not find character settings in the mod's RPaks or common packs: " + definition.asset +
				(lastError.empty() ? "" : "; " + lastError));
	return true;
}

void CModSystem::PrepareCharacterPersistence()
{
	AUTO_LOCK(m_ModListMutex);
	m_CharacterPersistenceReady = false;
	m_CharacterPdefCache.Clear();
	std::vector<ModCharacters::Definition> installed;
	std::string error;
	FOR_EACH_VEC(m_ModList, i)
	{
		if (!ModSystem_ResolveCharacterIds(m_ModList[i], error))
		{
			Error(eDLL_T::ENGINE, EXIT_FAILURE, "Character mod '%s': %s.\n", m_ModList[i]->id.String(), error.c_str());
			return;
		}
		// All installed declarations join the schema; enabled mods join the roster.
		for (const ModCharacters::Definition& definition : m_ModList[i]->customCharacters)
		{
			if (!ModCharacters::AddDefinition(installed, definition, error))
			{
				Error(eDLL_T::ENGINE, EXIT_FAILURE, "Character mod '%s': %s.\n", m_ModList[i]->id.String(), error.c_str());
				return;
			}
		}
	}
	ModCharacters::Registry legacyHistory;
	std::string statusSource;
	bool legacyRegistry = false;
	if (FileSystem()->FileExists(MOD_STATUS_LIST_FILE, "GAME") &&
		(!ModSystem_ReadText(MOD_STATUS_LIST_FILE, statusSource) ||
		 !ModCharacters::ReadModRegistry(statusSource, legacyHistory, legacyRegistry, error)))
	{
		Error(eDLL_T::ENGINE, EXIT_FAILURE, "Failed to read legacy character metadata in '%s': %s.\n", MOD_STATUS_LIST_FILE, error.c_str());
		return;
	}

	// Save only each mod's own declared characters, with no shared enum snapshot.
	struct CharacterMetadataFile
	{
		std::string path, source;
		std::vector<ModCharacters::Definition> characters;
	};
	std::vector<CharacterMetadataFile> metadataFiles;
	CUtlVector<CUtlString> files;
	if (FileSystem()->IsDirectory(MOD_BASE_DIRECTORY, "GAME"))
		RecursiveFindFilesMatchingName(files, MOD_BASE_DIRECTORY, MOD_SETTINGS_FILE, "GAME", '/');
	FOR_EACH_VEC(files, i)
	{
		std::unique_ptr<KeyValues> settings(ModSystem_LoadSettings(files[i].String()));
		if (!settings) continue;
		if (!settings->FindKey(ModCharacters::PERSISTENCE_KEY) && !settings->FindKey("CustomCharacters")) continue;
		std::string source;
		ModCharacters::Registry saved;
		bool found = false;
		if (!ModSystem_ReadText(files[i].String(), source) ||
			!ModCharacters::ReadModRegistry(source, saved, found, error))
		{
			Error(eDLL_T::ENGINE, EXIT_FAILURE, "Character metadata in '%s': %s.\n", files[i].String(), error.c_str());
			return;
		}
		CharacterMetadataFile metadata{files[i].String(), std::move(source), {}};
		bool loaded = false;
		FOR_EACH_VEC(m_ModList, modIndex)
		{
			const ModInstance_t* const mod = m_ModList[modIndex];
			if (ModCharacters::PdefPath((mod->basePath + MOD_SETTINGS_FILE).String()) != ModCharacters::PdefPath(metadata.path)) continue;
			metadata.characters = mod->customCharacters;
			loaded = true;
			break;
		}
		if (!IsEnabled())
		{
			// With mods disabled, use saved IDs only for paths still declared by
			// this installed mod. Removed declarations never remain as tombstones.
			KeyValues* const declarations = settings->FindKey("CustomCharacters");
			if (declarations)
				for (KeyValues* entry = declarations->GetFirstSubKey(); entry; entry = entry->GetNextKey())
					for (const auto& definition : saved.characters)
						if (definition.asset == entry->GetName())
						{
							metadata.characters.push_back(definition);
							if (!ModCharacters::AddDefinition(installed, definition, error))
							{
								Error(eDLL_T::ENGINE, EXIT_FAILURE, "Character metadata in '%s': %s.\n", files[i].String(), error.c_str());
								return;
							}
						}
		}
		else if (!loaded) continue; // A rejected mod must not rewrite its descriptor.
		metadataFiles.push_back(std::move(metadata));
	}
	if (installed.empty() && metadataFiles.empty() && !legacyRegistry)
		return;
	m_CharacterRegistryActive = true;

	unsigned int version = 0;
	CUtlString pdefPath;
	FileFindHandle_t handle;
	const char* file = FileSystem()->FindFirstEx("cfg/server/persistent_player_data_version_*.pdef", "GAME", &handle);
	while (file)
	{
		const std::string name = file;
		const std::string prefix = "persistent_player_data_version_";
		uint32_t candidate = 0;
		if (name.compare(0, prefix.size(), prefix) == 0 && name.size() > prefix.size() + 5 &&
			name.compare(name.size() - 5, 5, ".pdef") == 0 &&
			ModCharacters::ParseNumber(name.substr(prefix.size(), name.size() - prefix.size() - 5), candidate) &&
			candidate <= 65535 && candidate > version)
		{
			version = candidate;
			pdefPath.Format("cfg/server/%s", file);
		}
		file = FileSystem()->FindNext(handle);
	}
	FileSystem()->FindClose(handle);

	// Read the base enum afresh and append installed IDs, preserving its original
	// declarations/comments and importing no saved slot history.
	ModCharacters::Registry registry;
	std::string base, generated;
	bool prepared = false;
	if (!version || !ModSystem_ReadText(pdefPath.String(), base))
		error = "could not read the active legacy server pdef";
	else
		prepared = ModCharacters::AppendInstalledPdef(base, version, installed, registry, generated, error);
	if (!prepared)
	{
		Error(eDLL_T::ENGINE, EXIT_FAILURE, "Mod character persistence: %s.\n", error.c_str());
		return;
	}

	// Preserve the author-written declaration and only insert/update the SDK
	// metadata section. Avoid rewriting files when the snapshot is unchanged.
	for (const auto& metadataFile : metadataFiles)
	{
		std::string updated;
		if (!ModCharacters::WriteModCharacterMetadata(metadataFile.source, version, metadataFile.characters, updated, error) ||
			(updated != metadataFile.source && !ModSystem_WriteText(metadataFile.path.c_str(), updated)))
		{
			Error(eDLL_T::ENGINE, EXIT_FAILURE, "Failed to save character metadata in '%s': %s.\n", metadataFile.path.c_str(), error.c_str());
			return;
		}
	}
	// Remove an older global section after compacting the installed descriptors.
	if (legacyRegistry)
	{
		std::string cleanStatus;
		if (!ModCharacters::RemoveModRegistry(statusSource, cleanStatus, error) ||
			!ModSystem_WriteText(MOD_STATUS_LIST_FILE, cleanStatus))
		{
			Error(eDLL_T::ENGINE, EXIT_FAILURE, "Failed to remove migrated character metadata from '%s'.\n", MOD_STATUS_LIST_FILE);
			return;
		}
	}
	char fullPath[MAX_OSPATH] = {};
	FileSystem()->RelativePathToFullPath(pdefPath.String(), "GAME", fullPath, sizeof(fullPath));
	m_CharacterPdefCache.Set(pdefPath.String(), fullPath, std::move(generated));
	m_CharacterPersistenceReady = true;
	Msg(eDLL_T::ENGINE, "Mod characters: %zu declarations, %zu reserved eCharacterFlavor entries; cached pdef '%s' in SDK memory.\n",
		installed.size(), registry.keys.size(), pdefPath.String());
}

//-----------------------------------------------------------------------------
// Purpose: loads, updates, enforces and writes the mod status list
//-----------------------------------------------------------------------------
void CModSystem::UpdateModStatusList()
{
	CUtlMap<CUtlString, bool> enabledList(UtlStringLessFunc);
	LoadModStatusList(enabledList);
	
	LockModList();

	// from here, we determine whether or not to enable the loaded mod.
	FOR_EACH_VEC(m_ModList, i)
	{
		ModInstance_t* mod = m_ModList[i];
		Assert(mod->IsLoaded());

		if (!enabledList.HasElement(mod->id))
		{
			if (modsystem_debug.GetBool())
			{
				Msg(eDLL_T::ENGINE, "Mod '%s'(\"%s\") does not exist in '%s'; enabling...\n",
					mod->name.String(), mod->id.String(), MOD_STATUS_LIST_FILE);
			}

			mod->SetState(eModState::ENABLED);
		}
		else
		{
			const bool bEnable = enabledList.FindElement(mod->id, false);
			mod->SetState(bEnable ? eModState::ENABLED : eModState::DISABLED);

			if (modsystem_debug.GetBool())
			{
				Msg(eDLL_T::ENGINE, "Mod '%s'(\"%s\") exists in '%s' and is %s.\n",
					mod->name.String(), mod->id.String(), MOD_STATUS_LIST_FILE, ModSystem_StateToString(mod->state));
			}
		}
	}

	WriteModStatusList();
	UnlockModList(); // Unlock after to make sure nothing uses it during init.
}

//-----------------------------------------------------------------------------
// Purpose: loads the mod status file from the disk
// Input  : &enabledList - 
//-----------------------------------------------------------------------------
void CModSystem::LoadModStatusList(CUtlMap<CUtlString, bool>& enabledList)
{
    KeyValues* const pModList = FileSystem()->LoadKeyValues(
        IFileSystem::TYPE_COMMON, MOD_STATUS_LIST_FILE, "GAME");

    if (!pModList)
        return; // Does not exist, or failed to parse (check console).

    for (KeyValues* pSubKey = pModList->GetFirstSubKey();
        pSubKey != nullptr; pSubKey = pSubKey->GetNextKey())
    {
        if (ModCharacters::SameName(pSubKey->GetName(), ModCharacters::PERSISTENCE_KEY))
            continue;
        enabledList.Insert(pSubKey->GetName(), pSubKey->GetBool());
    }

    pModList->DeleteThis();
}

//-----------------------------------------------------------------------------
// Purpose: writes the mod status file to the disk
//-----------------------------------------------------------------------------
void CModSystem::WriteModStatusList()
{
	KeyValues kv("ModList");
	KeyValues* const previous = FileSystem()->LoadKeyValues(IFileSystem::TYPE_COMMON, MOD_STATUS_LIST_FILE, "GAME");
	if (!previous && FileSystem()->FileExists(MOD_STATUS_LIST_FILE, "GAME"))
	{
		Error(eDLL_T::ENGINE, EXIT_FAILURE, "Failed to read '%s'; refusing to overwrite reserved character persistence.\n", MOD_STATUS_LIST_FILE);
		return;
	}
	if (previous)
	{
		// Migration safeguard only: retain an older global registry until
		// PrepareCharacterPersistence has committed it to the mod descriptors.
		const KeyValues* const reserved = previous->FindKey(ModCharacters::PERSISTENCE_KEY);
		if (reserved)
			kv.AddSubKey(reserved->MakeCopy());
		previous->DeleteThis();
	}
	LockModList();

	FOR_EACH_VEC(m_ModList, i)
	{
		const ModInstance_t* mod = m_ModList[i];
		bool enabled = false;

		if (mod->state == eModState::ENABLED)
			enabled = true;

		kv.SetBool(mod->id.String(), enabled);
	}

	UnlockModList();

	CUtlBuffer buf = CUtlBuffer(ssize_t(0), 0, CUtlBuffer::TEXT_BUFFER);
	kv.RecursiveSaveToFile(buf, 0);
	const std::string text(static_cast<const char*>(buf.Base()), static_cast<size_t>(buf.TellPut()));
	if (!ModSystem_WriteText(MOD_STATUS_LIST_FILE, text))
		Error(eDLL_T::ENGINE, EXIT_FAILURE, "Failed to write mod status list '%s'.\n", MOD_STATUS_LIST_FILE);
}

//-----------------------------------------------------------------------------
// Purpose: returns the normalized mod ID for the given mod instance
// Input  : *mod - 
// Output : normalized mod ID (i.e. SDK.BaseMod gets returned as SDK_BaseMod)
//-----------------------------------------------------------------------------
const CUtlString& CModSystem::GetNormalizedModID(const ModInstance_t* const mod) const
{
	return m_ModIdHashMap[mod->idHashHandle];
}

//-----------------------------------------------------------------------------
// Purpose: 
// Input  : *_parentClass - 
//          &_basePath    - 
//-----------------------------------------------------------------------------
CModSystem::ModInstance_t::ModInstance_t(CModSystem* const _parentClass, const CUtlString& _basePath)
{
	parentClass = _parentClass;
	settingsKV = nullptr;

	hasSearchPath = false;
	hasPrecompiledScripts = false;

	basePath = _basePath;
	basePath.AppendSlash('/');

	SetState(eModState::LOADING);

	if (!ParseSettings())
	{
		SetState(eModState::UNLOADED);
		return;
	}

	// parse any additional info from mod.vdf
	ParseConVars();
	ParseLocalizationFiles();

	// add mod folder to search paths so files can be easily loaded from here
	// [rexx]: maybe this isn't ideal as the only way of finding the mod's files,
	//         as there may be name clashes in files where the engine
	//         won't really care about the input file name. it may be better to,
	//         where possible, request files by file path relative to root
	//         (i.e. including platform/mods/{mod}/)
	// [amos]: it might be better to pack core files into the VPK, and disable
	//         the filesystem cache to disk reroute to avoid the file name
	//         clashing problems, research required.
	FileSystem()->AddSearchPath(basePath.String(), "GAME", SearchPathAdd_t::PATH_ADD_TO_TAIL);
	hasSearchPath = true;

	const CUtlString scriptsRsonPath = basePath + GAME_SCRIPT_COMPILELIST;
	SetState(eModState::LOADED);
}

//-----------------------------------------------------------------------------
// Purpose: 
//-----------------------------------------------------------------------------
CModSystem::ModInstance_t::~ModInstance_t()
{
    nativePlugins.clear();
	if (settingsKV)
		delete settingsKV;

	if (hasSearchPath)
		FileSystem()->RemoveSearchPath(basePath.String(), "GAME");

	FOR_EACH_VEC(conVars, i)
	{
		ConVar* const cvar = conVars.Element(i);
		cvar->Shutdown(); // Removes it from the linked list.

		delete cvar;
	}
}

//-----------------------------------------------------------------------------
// Purpose: returns whether pak loading should happen for current playlist
// Input  : *targetPlaylist - 
// Output : true if we should load, false otherwise
//-----------------------------------------------------------------------------
bool CModSystem::ModInstance_t::ShouldLoadPaks(const char* const targetPlaylist) const
{
	Assert(settingsKV);
	const KeyValues* const pPlaylistsKV = settingsKV->FindKey("PakLoadOnPlaylists");

	// If the pak load filter is empty or absent, return true as that means no
	// filter should be applied here.
	if (!pPlaylistsKV || !pPlaylistsKV->GetFirstSubKey())
		return true;

	for (KeyValues* pSubKey = pPlaylistsKV->GetFirstSubKey();
		pSubKey != nullptr; pSubKey = pSubKey->GetNextKey())
	{
		if (!pSubKey->GetBool())
			continue; // Pak load is disabled on this mode.

		if (V_strcmp(pSubKey->GetName(), targetPlaylist) == 0)
			return true;
	}

	// Current playlist not found in filter, paks shouldn't be loaded.
	return false;
}

//-----------------------------------------------------------------------------
// Purpose: gets a keyvalue from settings KV, and logs an error on failure
// Input  : *settingsPath - 
//          *key          - 
// Output : pointer to KeyValues object
//-----------------------------------------------------------------------------
KeyValues* CModSystem::ModInstance_t::GetSettingsKeyRequired(
	const char* settingsPath, const char* key) const
{
	KeyValues* const pKeyValue = settingsKV->FindKey(key);

	if (!pKeyValue)
	{
		Error(eDLL_T::ENGINE, NO_ERROR,
			"Mod settings \"%s\" is missing key \"%s\" which is required; skipping...\n",
			settingsPath, key);

		return nullptr;
	}

	return pKeyValue;
}

//-----------------------------------------------------------------------------
// Purpose: gets a string value from settings KV, and logs an error on failure
// Input  : *mod          - 
//          *settingsPath - 
//          *key          - 
//          &out          - 
// Output : true on success, false otherwise
//-----------------------------------------------------------------------------
static bool ModSystem_GetSettingsKeyValueString(CModSystem::ModInstance_t* const mod, const char* settingsPath, const char* const key, CUtlString& out)
{
	KeyValues* const pKeyValue = mod->GetSettingsKeyRequired(settingsPath, key);

	if (!pKeyValue)
		return false;

	const char* const value = pKeyValue->GetString();

	if (!value[0])
	{
		Error(eDLL_T::ENGINE, NO_ERROR,
			"Mod settings \"%s\" contains key \"%s\" with no value; skipping...\n",
			settingsPath, key);

		return false;
	}

	out = value;
	return true;
}

#define MIN_MOD_ID_LENGTH 4

//-----------------------------------------------------------------------------
// Purpose: make sure mod ID's are valid (version numbers for example shouldn't
//          be used inside mod ID's since we have a dedicated "version" field
//          for this. Mod ID's are also used to generate the script entry point
//          callback names, and in the future they can be used for even more
//          automation to significantly reduce the surface area for user error.
//-----------------------------------------------------------------------------
static bool ModSystem_ValidateModID(const CUtlString& modId, const char* const settingsPath)
{
	const ssize_t modIdLength = modId.Length();
	const char* const pModId = modId.String();

	if (modIdLength < MIN_MOD_ID_LENGTH)
	{
		Error(eDLL_T::ENGINE, NO_ERROR, "Mod settings \"%s\" has ID \"%s\" with length %zd, however the minimum length is %zd; skipping...\n",
			settingsPath, pModId, modIdLength, (ssize_t)MIN_MOD_ID_LENGTH);

		return false;
	}

	const size_t pos = strspn(pModId, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz._");
	const bool hasInvalidChars = pModId[pos] != '\0';

	if (hasInvalidChars)
	{
		Error(eDLL_T::ENGINE, NO_ERROR, "Mod settings \"%s\" has ID \"%s\" containing disallowed characters. ID's can only contain letters, periods (.) and underscores (_); skipping...\n",
			settingsPath, pModId);

		return false;
	}

	return true;
}

//-----------------------------------------------------------------------------
// Purpose: loads the settings KV and parses the main values
// Output : true on success, false otherwise
//-----------------------------------------------------------------------------
bool CModSystem::ModInstance_t::ParseSettings()
{
	const CUtlString settingsPath = basePath + MOD_SETTINGS_FILE;
	const char* const pSettingsPath = settingsPath.String();

	settingsKV = ModSystem_LoadSettings(pSettingsPath);

	if (!settingsKV)
	{
		Error(eDLL_T::ENGINE, NO_ERROR,
			"Failed to parse mod settings \"%s\"; skipping...\n", pSettingsPath);
		return false;
	}

	// "author" "MyName"
	if (!ModSystem_GetSettingsKeyValueString(this, pSettingsPath, "author", author))
		return false;

	// "name" "An R5Reloaded Mod"
	if (!ModSystem_GetSettingsKeyValueString(this, pSettingsPath, "name", name))
		return false;

	// "id" "r5reloaded.TestMod"
	if (!ModSystem_GetSettingsKeyValueString(this, pSettingsPath, "id", id))
		return false;

	if (!ModSystem_ValidateModID(id, pSettingsPath))
		return false;

	// "description" "This mod does X and Y using Z"
	if (!ModSystem_GetSettingsKeyValueString(this, pSettingsPath, "description", description))
		return false;

	// "version" "1.0.0"
	if (!ModSystem_GetSettingsKeyValueString(this, pSettingsPath, "version", version))
		return false;

	return ParseCustomCharacters();
}

//-----------------------------------------------------------------------------
// Purpose: parses and registers convars listed in settings KV
//-----------------------------------------------------------------------------
void CModSystem::ModInstance_t::ParseConVars()
{
	Assert(settingsKV);
	const KeyValues* pConVars = settingsKV->FindKey("ConVars");

	if (!pConVars)
		return;

	for (KeyValues* pSubKey = pConVars->GetFirstSubKey();
		pSubKey != nullptr; pSubKey = pSubKey->GetNextKey())
	{
		const char* pszName = pSubKey->GetName();
		const char* pszFlagsString = pSubKey->GetString("flags", "NONE");
		const char* pszHelpString = pSubKey->GetString("helpText");
		const char* pszUsageString = pSubKey->GetString("usageText");

		KeyValues* pValues = pSubKey->FindKey("Values");

		const char* pszDefaultValue = "0";
		bool bMin = false;
		bool bMax = false;
		float fMin = 0.f;
		float fMax = 0.f;

		if (pValues)
		{
			pszDefaultValue = pValues->GetString("default", "0");

			// minimum cvar value
			if (pValues->FindKey("min"))
			{
				bMin = true; // has min value
				fMin = pValues->GetFloat("min", 0.f);
			}

			// maximum cvar value
			if (pValues->FindKey("max"))
			{
				bMax = true; // has max value
				fMax = pValues->GetFloat("max", 1.f);
			}
		}

		int flags;
		if (ConVar_ParseFlagString(pszFlagsString, flags, pszName))
		{
			if (g_pCVar->FindCommandBase(pszName) != nullptr)
			{
				Warning(eDLL_T::ENGINE, "Failed to register ConVar \"%s\" for mod '%s'(\"%s\"); already registered.\n",
					pszName, name.String(), id.String());

				continue;
			}

			ConVar* cvar = new ConVar(pszName, pszDefaultValue, flags, pszHelpString, bMin, fMin, bMax, fMax, nullptr, pszUsageString);

			if (!cvar)
			{
				// Quit as we ran out of memory.
				Error(eDLL_T::ENGINE, EXIT_FAILURE, "Failed to register ConVar \"%s\" for mod '%s'(\"%s\"); allocation failure.\n",
					pszName, name.String(), id.String());

				return;
			}

			conVars.AddToTail(cvar);
		}
	}
}

//-----------------------------------------------------------------------------
// Purpose: parses and stores localization file paths in a vector
//-----------------------------------------------------------------------------
void CModSystem::ModInstance_t::ParseLocalizationFiles()
{
	Assert(settingsKV);
	const KeyValues* pLocalizationFiles = settingsKV->FindKey("LocalizationFiles");

	if (!pLocalizationFiles)
		return;

	for (KeyValues* pSubKey = pLocalizationFiles->GetFirstSubKey();
		pSubKey != nullptr; pSubKey = pSubKey->GetNextKey())
	{
		localizationFiles.AddToTail(basePath + pSubKey->GetName());
	}
}

CModSystem g_ModSystem;

bool CModSystem::ModInstance_t::ParseCustomCharacters()
{
	const KeyValues* const declarations = settingsKV->FindKey("CustomCharacters");
	if (!declarations)
		return true;
	for (KeyValues* entry = declarations->GetFirstSubKey(); entry; entry = entry->GetNextKey())
	{
		ModCharacters::Definition definition;
		definition.asset = entry->GetName();
		if (!ModCharacters::ValidAsset(definition.asset))
		{
			Error(eDLL_T::ENGINE, NO_ERROR, "Mod '%s' has an invalid CustomCharacters path '%s'; use only the lowercase settings asset path. Skipping mod...\n",
				id.String(), entry->GetName());
			return false;
		}
		if (std::none_of(customCharacters.begin(), customCharacters.end(), [&definition](const ModCharacters::Definition& existing) {
			return existing.asset == definition.asset;
		}))
			customCharacters.push_back(definition); // Resolve uniqueId from its RPak before preparing the pdef.
	}
	return true;
}
