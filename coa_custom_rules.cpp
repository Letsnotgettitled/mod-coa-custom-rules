#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <array>
#include <cstring>

#include "CoaPluginApi.h"
#include "DBCStores.h"
#include "DBCStructure.h"
#include "LFGMgr.h"
#include "Log.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "WorldPacket.h"
#include "WorldSession.h"

namespace
{
    static const std::array<PvPDifficultyEntry, 19> sCustomCoABattlegroundBrackets =
    { {
        // Warsong Gulch (Map 489): 10-19, 20-29, 30-39, 40-49, 50-59, 60
        { 489, 0, 10, 19, 0 },
        { 489, 1, 20, 29, 0 },
        { 489, 2, 30, 39, 0 },
        { 489, 3, 40, 49, 0 },
        { 489, 4, 50, 59, 0 },
        { 489, 5, 60, 60, 0 },
        // Arathi Basin (Map 529): 15-19, 20-29, 30-39, 40-49, 50-59, 60
        { 529, 0, 15, 19, 0 },
        { 529, 1, 20, 29, 0 },
        { 529, 2, 30, 39, 0 },
        { 529, 3, 40, 49, 0 },
        { 529, 4, 50, 59, 0 },
        { 529, 5, 60, 60, 0 },
        // Eye of the Storm (Map 566): 30-39, 40-49, 50-59, 60
        { 566, 0, 30, 39, 0 },
        { 566, 1, 40, 49, 0 },
        { 566, 2, 50, 59, 0 },
        { 566, 3, 60, 60, 0 },
        // Alterac Valley (Map 30): 50-59, 60
        { 30, 1, 50, 59, 0 },
        { 30, 2, 60, 60, 0 },
        // Isle of Conquest (Map 628): level 60 bracket
        { 628, 0, 60, 60, 0 }
    } };

    void* ResolveImportTarget(void* fn)
    {
        uint8_t* p = reinterpret_cast<uint8_t*>(fn);
        for (int i = 0; i < 4 && p; ++i)
        {
            if (p[0] == 0xFF && p[1] == 0x25)
            {
                int32_t disp = 0;
                std::memcpy(&disp, p + 2, sizeof(disp));
                p = *reinterpret_cast<uint8_t**>(p + 6 + disp);
            }
            else if (p[0] == 0xE9)
            {
                int32_t disp = 0;
                std::memcpy(&disp, p + 1, sizeof(disp));
                p = p + 5 + disp;
            }
            else
                break;
        }
        return p;
    }

    struct StaticTrampoline
    {
        uint8_t* target = nullptr;
        uint8_t* stub = nullptr;
        uint8_t saved[16] = {};
        size_t stolen = 14;
        bool active = false;

        // Steal 14+ bytes cleanly on x64 prologue (push rbx / sub rsp, imm8 / mov ...) and append jump back
        bool Install(void* fnOrThunk, void* hookFn, size_t stealLen = 15)
        {
            if (!fnOrThunk || !hookFn || active)
                return false;
            target = reinterpret_cast<uint8_t*>(ResolveImportTarget(fnOrThunk));
            if (!target)
                return false;
            stolen = stealLen;
            stub = reinterpret_cast<uint8_t*>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
            if (!stub)
                return false;

            std::memcpy(saved, target, stolen);
            std::memcpy(stub, target, stolen);
            // Jump back from stub + stolen -> target + stolen
            stub[stolen + 0] = 0xFF;
            stub[stolen + 1] = 0x25;
            std::memset(stub + stolen + 2, 0x00, 4);
            uint64_t retAddr = reinterpret_cast<uint64_t>(target + stolen);
            std::memcpy(stub + stolen + 6, &retAddr, 8);

            DWORD oldProt = 0;
            if (!VirtualProtect(target, stolen, PAGE_EXECUTE_READWRITE, &oldProt))
                return false;
            target[0] = 0xFF;
            target[1] = 0x25;
            std::memset(target + 2, 0x00, 4);
            uint64_t hookAddr = reinterpret_cast<uint64_t>(hookFn);
            std::memcpy(target + 6, &hookAddr, 8);
            if (stolen > 14)
                std::memset(target + 14, 0x90, stolen - 14);
            VirtualProtect(target, stolen, oldProt, &oldProt);
            FlushInstructionCache(GetCurrentProcess(), target, stolen);
            active = true;
            return true;
        }

        void Remove()
        {
            if (!active || !target)
                return;
            DWORD oldProt = 0;
            if (VirtualProtect(target, stolen, PAGE_EXECUTE_READWRITE, &oldProt))
            {
                std::memcpy(target, saved, stolen);
                VirtualProtect(target, stolen, oldProt, &oldProt);
                FlushInstructionCache(GetCurrentProcess(), target, stolen);
            }
            if (stub)
            {
                VirtualFree(stub, 0, MEM_RELEASE);
                stub = nullptr;
            }
            active = false;
        }
    };

    StaticTrampoline g_trampByLevel;
    StaticTrampoline g_trampById;
    StaticTrampoline g_trampProposal;
    thread_local uint32 g_rolledDungeonEntry = 0;

    PvPDifficultyEntry const* Hook_GetBattlegroundBracketByLevel(uint32 mapid, uint32 level)
    {
        if (level <= 60)
        {
            for (PvPDifficultyEntry const& entry : sCustomCoABattlegroundBrackets)
                if (entry.mapId == mapid && entry.minLevel <= level && level <= entry.maxLevel)
                    return &entry;
        }
        using Fn = PvPDifficultyEntry const* (*)(uint32, uint32);
        return reinterpret_cast<Fn>(g_trampByLevel.stub)(mapid, level);
    }

    PvPDifficultyEntry const* Hook_GetBattlegroundBracketById(uint32 mapid, BattlegroundBracketId id)
    {
        for (PvPDifficultyEntry const& entry : sCustomCoABattlegroundBrackets)
            if (entry.mapId == mapid && entry.GetBracketId() == id)
                return &entry;
        using Fn = PvPDifficultyEntry const* (*)(uint32, BattlegroundBracketId);
        return reinterpret_cast<Fn>(g_trampById.stub)(mapid, id);
    }

    void __fastcall Hook_SendLfgUpdateProposal(WorldSession* self, lfg::LfgProposal const& proposal)
    {
        g_rolledDungeonEntry = sLFGMgr->GetLFGDungeonEntry(proposal.dungeonId);
        using Fn = void(__fastcall*)(WorldSession*, lfg::LfgProposal const&);
        reinterpret_cast<Fn>(g_trampProposal.stub)(self, proposal);
        g_rolledDungeonEntry = 0;
    }

    class CoaCustomRulesServerScript : public ServerScript
    {
    public:
        CoaCustomRulesServerScript() : ServerScript("CoaCustomRulesServerScript") { }

        bool CanPacketSend(WorldSession* /*session*/, WorldPacket const& packet) override
        {
            if (packet.GetOpcode() == SMSG_LFG_PROPOSAL_UPDATE && g_rolledDungeonEntry != 0 && packet.size() >= 4)
            {
                auto* mutableData = const_cast<uint8_t*>(packet.contents());
                std::memcpy(mutableData, &g_rolledDungeonEntry, sizeof(uint32));
            }
            return true;
        }
    };

    class CoaCustomRulesPlayerScript : public PlayerScript
    {
    public:
        CoaCustomRulesPlayerScript() : PlayerScript("CoaCustomRulesPlayerScript") { }

        void OnPlayerAfterUpdate(Player* player, uint32 /*p_time*/) override
        {
            if (player && player->HasAura(71328))
                player->RemoveAurasDueToSpell(71328);
        }
    };

    bool PluginRegisterScripts()
    {
        new CoaCustomRulesServerScript();
        new CoaCustomRulesPlayerScript();
        return true;
    }

    bool PluginStartup()
    {
        bool ok1 = g_trampByLevel.Install(reinterpret_cast<void*>(&GetBattlegroundBracketByLevel), reinterpret_cast<void*>(&Hook_GetBattlegroundBracketByLevel), 15);
        bool ok2 = g_trampById.Install(reinterpret_cast<void*>(&GetBattlegroundBracketById), reinterpret_cast<void*>(&Hook_GetBattlegroundBracketById), 15);
        auto fn = &WorldSession::SendLfgUpdateProposal;
        bool ok3 = g_trampProposal.Install(*reinterpret_cast<void**>(&fn), reinterpret_cast<void*>(&Hook_SendLfgUpdateProposal), 15);
        LOG_INFO("server.loading", "coa-custom-rules: Active (brackets={}/{}, lfgReveal={})", ok1, ok2, ok3);
        return true;
    }

    void PluginStopping()
    {
        g_trampProposal.Remove();
        g_trampById.Remove();
        g_trampByLevel.Remove();
    }

    bool PluginDrain() { return true; }
    void PluginFinalize() { }
}

COA_PLUGIN_DEFINE("coa-custom-rules", "1.0.0", PluginRegisterScripts, PluginStartup, PluginStopping, PluginDrain, PluginFinalize)