#pragma once
// Include once from vscript_shared.cpp, after core/stdafx.h.
#include "remote_capacity.h"
#include "remote_capacity_verify.h"

namespace
{
static remote_capacity::AppendFn s_remoteCapacityOriginal = nullptr;
static remote_capacity::Registry* s_remoteCapacityRegistry = nullptr;
static unsigned char* s_remoteCapacityPool = nullptr;
static bool s_remoteCapacityHookRequested = false;

// Expand only the supported registry's payload storage; preserve its wire IDs.
bool RemoteCapacity_Append(remote_capacity::Registry* reg, void* closure, unsigned char isUi, unsigned char found,
	signed char length, const unsigned char* bytes)
{
	if (reg != s_remoteCapacityRegistry)
		return s_remoteCapacityOriginal(reg, closure, isUi, found, length, bytes);
	return remote_capacity::Append(
		reg, s_remoteCapacityPool, remote_capacity::kPoolSize, closure, isUi, found, length, bytes);
}

void RemoteCapacity_Detour(bool attach)
{
	if (!attach)
	{
		if (s_remoteCapacityHookRequested)
		{
			const LONG err = DetourDetach(&s_remoteCapacityOriginal, &RemoteCapacity_Append);
			if (err == NO_ERROR)
				s_remoteCapacityHookRequested = false;
			else
				Warning(eDLL_T::COMMON, "Remote signature pool detach refused (%ld)\n", err);
		}
		// Deliberately do not release the 32 KiB allocation. Native registry entries
		// can still reference it after SDK detachment. Windows reclaims it at exit.
		return;
	}
	if (s_remoteCapacityHookRequested)
		return;
	const auto* image = reinterpret_cast<const unsigned char*>(g_GameDll.GetModuleBase());
	if (!remote_capacity::VerifyImage(image, g_GameDll.GetModuleSize()))
	{
		Warning(eDLL_T::COMMON, "Remote signature pool: unsupported executable; original limits retained\n");
		return;
	}
	auto* reg =
		reinterpret_cast<remote_capacity::Registry*>(const_cast<unsigned char*>(image) + remote_capacity::kRegistryRva);
	const auto* state = reinterpret_cast<const std::int32_t*>(image + 0x256057d8);
	if (reg->count != 0 || reg->used != 0 || *state != 0)
	{
		Warning(eDLL_T::COMMON, "Remote signature pool: late attach refused; restart required\n");
		return;
	}
	if (!s_remoteCapacityPool)
		s_remoteCapacityPool = static_cast<unsigned char*>(
			VirtualAlloc(nullptr, remote_capacity::kPoolSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
	if (!s_remoteCapacityPool)
	{
		Warning(eDLL_T::COMMON, "Remote signature pool allocation failed; original limits retained\n");
		return;
	}
	s_remoteCapacityRegistry = reg;
	s_remoteCapacityOriginal =
		reinterpret_cast<remote_capacity::AppendFn>(const_cast<unsigned char*>(image) + remote_capacity::kAppendRva);
	const LONG err = DetourAttach(&s_remoteCapacityOriginal, &RemoteCapacity_Append);
	if (err != NO_ERROR)
	{
		Warning(eDLL_T::COMMON, "Remote signature pool hook refused (%ld); original limits retained\n", err);
		return;
	}
	s_remoteCapacityHookRequested = true;
	Msg(eDLL_T::COMMON, "Remote signature pool enabled: 32768 bytes, original 256 wire entries\n");
}
}
