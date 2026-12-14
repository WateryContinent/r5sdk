#pragma once
#include "rui_atlas_capacity.h"
namespace
{
static unsigned char* s_ruiAtlasStorage{};
static unsigned char* s_ruiAtlasImage{};
using RuiAtlasAllocateFn = void* (*)(void*, std::size_t);
static RuiAtlasAllocateFn s_ruiAtlasAllocate{};
static bool s_ruiAtlasHook{};

// Reject exhausted atlas allocations before the native free-list masks alias a live slot.
void* RuiAtlasAllocate(void* descriptor, std::size_t stride)
{
	auto* pool = reinterpret_cast<rui_atlas_capacity::Pool*>(static_cast<unsigned char*>(descriptor) + 16);
	if (pool == reinterpret_cast<void*>(s_ruiAtlasImage + rui_atlas_capacity::poolRva) &&
		!rui_atlas_capacity::CanAllocate(*pool))
	{
		Error(eDLL_T::ENGINE, EXIT_FAILURE,
			"UI atlas pool exhausted or invalid: used=%d capacity=%d head=%d tail=%d stride=%d storage=%p; refusing an aliased atlas record\n",
			pool->used, pool->capacity, pool->head, pool->tail, pool->stride, pool->storage);
		return nullptr;
	}
	return s_ruiAtlasAllocate(descriptor, stride);
}

// Verify every native reader before redirecting the process-lifetime pool.
void RuiAtlasCapacity_Detour(bool attach)
{
	if (!attach)
	{
		if (s_ruiAtlasHook)
		{
			const LONG result = DetourDetach(&s_ruiAtlasAllocate, &RuiAtlasAllocate);
			if (result == NO_ERROR)
				s_ruiAtlasHook = false;
			else
				Warning(eDLL_T::ENGINE, "UI atlas guard detach refused (%ld)\n", result);
		}
		return;
	}
	if (s_ruiAtlasStorage)
		return;
	auto* image = reinterpret_cast<unsigned char*>(g_GameDll.GetModuleBase());
	const auto size = g_GameDll.GetModuleSize();
	if (!rui_atlas_capacity::VerifyImage(image, size))
	{
		Warning(eDLL_T::ENGINE, "UI atlas capacity: unsupported executable; original limits retained\n");
		return;
	}
	const auto* pool = reinterpret_cast<const rui_atlas_capacity::Pool*>(image + rui_atlas_capacity::poolRva);
	if (pool->capacity || pool->storage || pool->used)
	{
		Warning(eDLL_T::ENGINE, "UI atlas capacity: late attach refused; restart required\n");
		return;
	}
	SYSTEM_INFO info{};
	GetSystemInfo(&info);
	const auto granularity = static_cast<std::uintptr_t>(info.dwAllocationGranularity);
	const auto base = reinterpret_cast<std::uintptr_t>(image);
	auto candidate = (base + size + granularity - 1) & ~(granularity - 1);
	unsigned char* storage = nullptr;
	while (candidate < base + rui_atlas_capacity::pins[0].rva + INT32_MAX - rui_atlas_capacity::storageSize)
	{
		MEMORY_BASIC_INFORMATION region{};
		if (!VirtualQuery(reinterpret_cast<void*>(candidate), &region, sizeof(region)))
			break;
		if (region.State == MEM_FREE && region.RegionSize >= rui_atlas_capacity::storageSize)
			storage = static_cast<unsigned char*>(VirtualAlloc(reinterpret_cast<void*>(candidate),
				rui_atlas_capacity::storageSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
		if (storage)
			break;
		const auto next = reinterpret_cast<std::uintptr_t>(region.BaseAddress) + region.RegionSize;
		if (next <= candidate)
			break;
		candidate = (next + granularity - 1) & ~(granularity - 1);
	}
	rui_atlas_capacity::Edits edits{};
	if (!storage || !rui_atlas_capacity::BuildEdits(image, storage, edits))
	{
		if (storage)
			VirtualFree(storage, 0, MEM_RELEASE);
		return;
	}
	std::array<DWORD, std::tuple_size<rui_atlas_capacity::Edits>::value> protections{};
	std::size_t writable = 0;
	for (const auto& edit : edits)
	{
		if (!VirtualProtect(image + edit.rva, edit.size, PAGE_EXECUTE_READWRITE, &protections[writable]))
			break;
		++writable;
	}
	// Two edits share a page; restore in reverse order to retain its original protection.
	if (writable != edits.size())
	{
		while (writable)
		{
			--writable;
			DWORD ignored;
			VirtualProtect(image + edits[writable].rva, edits[writable].size, protections[writable], &ignored);
		}
		VirtualFree(storage, 0, MEM_RELEASE);
		return;
	}
	s_ruiAtlasAllocate = reinterpret_cast<RuiAtlasAllocateFn>(image + rui_atlas_capacity::pins[3].rva);
	const LONG result = DetourAttach(&s_ruiAtlasAllocate, &RuiAtlasAllocate);
	if (result == NO_ERROR)
		for (const auto& edit : edits)
			std::memcpy(image + edit.rva, edit.bytes.data(), edit.size);
	while (writable)
	{
		--writable;
		DWORD ignored;
		VirtualProtect(image + edits[writable].rva, edits[writable].size, protections[writable], &ignored);
	}
	if (result != NO_ERROR)
	{
		VirtualFree(storage, 0, MEM_RELEASE);
		return;
	}
	for (const auto& edit : edits)
		FlushInstructionCache(GetCurrentProcess(), image + edit.rva, edit.size);
	s_ruiAtlasImage = image;
	s_ruiAtlasStorage = storage;
	s_ruiAtlasHook = true;
	// Native initialized slots/indices can outlive SDK detach. Keep this allocation and code for process lifetime.
	Msg(eDLL_T::ENGINE, "UI atlas storage enabled: 126 slots (native 30); guarded exhaustion\n");
}
}
