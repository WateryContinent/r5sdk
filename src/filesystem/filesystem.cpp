#include "core/stdafx.h"
#include "filesystem/filesystem.h"
#include "pluginsystem/modsystem.h"
#include "tier1/utlbuffer.h"

///////////////////////////////////////////////////////////////////////////////
CFileSystem_Stdio** g_pFullFileSystem  = nullptr;
CFileSystem_Stdio* g_pFileSystem_Stdio = nullptr;

CFileSystem_Stdio* FileSystem()
{
	return g_pFileSystem_Stdio;
}

bool FileSystem_ReadFile(IBaseFileSystem* fileSystem, const char* fileName, const char* pathID,
	CUtlBuffer& buffer, ssize_t maxBytes, ptrdiff_t startingByte, FSAllocFunc_t allocator)
{
	std::string cached;
	if ((pathID && V_stricmp(pathID, "GAME")) || !ModSystem()->GetCachedCharacterPdef(fileName, cached))
		return CBaseFileSystem__ReadFile(fileSystem, fileName, pathID, buffer, maxBytes, startingByte, allocator);
	size_t count = 0;
	if (!ModCharacters::PdefReadRange(cached.size(), maxBytes, startingByte, count))
		return false;
	if (allocator)
	{
		void* const data = allocator(fileName, static_cast<unsigned int>(count + 1));
		if (!data) return false;
		buffer.SetExternalBuffer(data, static_cast<ssize_t>(count + 1), 0, buffer.GetFlags() & ~CUtlBuffer::EXTERNAL_GROWABLE);
	}
	buffer.Put(cached.data() + startingByte, static_cast<ssize_t>(count));
	Msg(eDLL_T::ENGINE, "Mod characters: served cached pdef '%s' (%zu bytes).\n", fileName, count);
	return buffer.IsValid();
}
