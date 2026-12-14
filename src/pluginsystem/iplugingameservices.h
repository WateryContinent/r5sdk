#pragma once
#define PLUGIN_GAME_SERVICES_VERSION "VPluginGameServices001"

struct SQVM;
struct RuiFuncs_s;
struct RuiTracker_s;
struct PakGlobalState_s;
class CClientEntityList;
class CEngineTraceClient;

// The host owns these objects. Client-only functions are null on dedicated
// hosts. Entity and trace systems can change during engine initialization.
struct PluginGameServices
{
    bool (*InMainThread)();
    bool (*GetScriptEntity)(SQVM*, void**);
    PakGlobalState_s* (*PakState)();
    uint64_t (*PakGuid)(const char*);
    CClientEntityList* (*ClientEntities)();
    CEngineTraceClient* (*ClientTrace)();
    bool (*ValidViewSlot)(int);
    RuiFuncs_s* (*RuiFunctions)();
    RuiTracker_s* (*RuiTracker)();
    void (*DestroyRui)(uint32_t);
    bool (*LoadPanelRui)(void*, void*);
};
