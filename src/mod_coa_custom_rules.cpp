#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <array>
#include <cstring>

// Expose LFGMgr::ProposalsStore cleanly before any header includes LFGMgr.h
#define private public
#include "LFGMgr.h"
#undef private

#include "DBCStores.h"
#include "DBCStructure.h"
#include "DatabaseEnv.h"
#include "Log.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "WorldPacket.h"
#include "WorldSession.h"

namespace
{
    static const std::array<PvPDifficultyEntry, 32> sCustomCoABattlegroundBrackets =
    { {
        // Warsong Gulch (Map 489): 10-19, 20-29, 30-39, 40-49, 50-59, 60
        { 489, 0, 10, 19, 0 },
        { 489, 1, 20, 29, 0 },
        { 489, 2, 30, 39, 0 },
        { 489, 3, 40, 49, 0 },
        { 489, 4, 50, 59, 0 },
        { 489, 5, 60, 60, 0 },
        { 489, 6, 61, 69, 0 },
        { 489, 7, 70, 79, 0 },
        { 489, 8, 80, 80, 0 },
        // Arathi Basin (Map 529): 15-19, 20-29, 30-39, 40-49, 50-59, 60
        { 529, 0, 15, 19, 0 },
        { 529, 1, 20, 29, 0 },
        { 529, 2, 30, 39, 0 },
        { 529, 3, 40, 49, 0 },
        { 529, 4, 50, 59, 0 },
        { 529, 5, 60, 60, 0 },
        { 529, 6, 61, 69, 0 },
        { 529, 7, 70, 79, 0 },
        { 529, 8, 80, 80, 0 },
        // Eye of the Storm (Map 566): 30-39, 40-49, 50-59, 60
        { 566, 0, 30, 39, 0 },
        { 566, 1, 40, 49, 0 },
        { 566, 2, 50, 59, 0 },
        { 566, 3, 60, 60, 0 },
        { 566, 4, 61, 69, 0 },
        { 566, 5, 70, 79, 0 },
        { 566, 6, 80, 80, 0 },
        // Alterac Valley (Map 30): 50-59, 60
        { 30, 1, 50, 59, 0 },
        { 30, 2, 60, 60, 0 },
        { 30, 3, 61, 70, 0 },
        { 30, 4, 71, 79, 0 },
        { 30, 5, 80, 80, 0 },
        // Isle of Conquest (Map 628): level 60 bracket + 71-80 fallback
        { 628, 0, 60, 60, 0 },
        { 628, 1, 71, 80, 0 }
    } };

    uint32 BgTypeIdFromMapId(uint32 mapId)
    {
        switch (mapId)
        {
            case 30:  return 1;  // BATTLEGROUND_AV
            case 489: return 2;  // BATTLEGROUND_WS
            case 529: return 3;  // BATTLEGROUND_AB
            case 566: return 7;  // BATTLEGROUND_EY (Eye of the Storm)
            case 628: return 30; // BATTLEGROUND_IC (Isle of Conquest)
            default:  return 0;
        }
    }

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

    struct EntryRedirect
    {
        uint8_t* target = nullptr;
        uint8_t saved[14] = {};
        bool active = false;

        bool Install(void* fnOrThunk, void* hookFn)
        {
            if (!fnOrThunk || !hookFn || active)
                return false;
            target = reinterpret_cast<uint8_t*>(ResolveImportTarget(fnOrThunk));
            if (!target)
                return false;
            DWORD oldProt = 0;
            if (!VirtualProtect(target, 14, PAGE_EXECUTE_READWRITE, &oldProt))
                return false;
            std::memcpy(saved, target, 14);
            target[0] = 0xFF;
            target[1] = 0x25;
            std::memset(target + 2, 0x00, 4);
            uint64_t hookAddr = reinterpret_cast<uint64_t>(hookFn);
            std::memcpy(target + 6, &hookAddr, 8);
            VirtualProtect(target, 14, oldProt, &oldProt);
            FlushInstructionCache(GetCurrentProcess(), target, 14);
            active = true;
            return true;
        }

        void Remove()
        {
            if (!active || !target)
                return;
            DWORD oldProt = 0;
            if (VirtualProtect(target, 14, PAGE_EXECUTE_READWRITE, &oldProt))
            {
                std::memcpy(target, saved, 14);
                VirtualProtect(target, 14, oldProt, &oldProt);
                FlushInstructionCache(GetCurrentProcess(), target, 14);
            }
            active = false;
        }
    };

    EntryRedirect g_hookByLevel;
    EntryRedirect g_hookById;

    PvPDifficultyEntry const* Hook_GetBattlegroundBracketByLevel(uint32 mapid, uint32 level)
    {
        for (PvPDifficultyEntry const& entry : sCustomCoABattlegroundBrackets)
            if (entry.mapId == mapid && entry.minLevel <= level && level <= entry.maxLevel)
                return &entry;
        return nullptr;
    }

    PvPDifficultyEntry const* Hook_GetBattlegroundBracketById(uint32 mapid, BattlegroundBracketId id)
    {
        for (PvPDifficultyEntry const& entry : sCustomCoABattlegroundBrackets)
            if (entry.mapId == mapid && entry.GetBracketId() == id)
                return &entry;
        return nullptr;
    }

    class CoaCustomRulesWorldScript : public WorldScript
    {
    public:
        CoaCustomRulesWorldScript() : WorldScript("CoaCustomRulesWorldScript") { }

        void OnBeforeConfigLoad(bool reload) override
        {
            if (reload)
                return;

            // Re-enable Eye of the Storm (7), Isle of Conquest (30), and Random Battleground (32)
            WorldDatabase.DirectExecute("DELETE FROM `disables` WHERE `sourceType` = 3 AND `entry` IN (7, 30, 32)");

            // Align battleground_template MinLvl with our custom CoA PvP brackets
            WorldDatabase.DirectExecute("UPDATE `battleground_template` SET `MinLvl` = 50 WHERE `ID` = 1");  // AV: 50-59, 60
            WorldDatabase.DirectExecute("UPDATE `battleground_template` SET `MinLvl` = 10 WHERE `ID` = 2");  // WSG: 10-60
            WorldDatabase.DirectExecute("UPDATE `battleground_template` SET `MinLvl` = 15 WHERE `ID` = 3");  // AB: 15-60
            WorldDatabase.DirectExecute("UPDATE `battleground_template` SET `MinLvl` = 30 WHERE `ID` = 7");  // EoTS: 30-60
            WorldDatabase.DirectExecute("UPDATE `battleground_template` SET `MinLvl` = 60 WHERE `ID` = 30"); // IoC: 60
            WorldDatabase.DirectExecute("UPDATE `battleground_template` SET `MinLvl` = 10 WHERE `ID` = 32"); // Random BG: 10-60
        }

        void OnStartup() override
        {
            bool ok1 = g_hookByLevel.Install(reinterpret_cast<void*>(&GetBattlegroundBracketByLevel), reinterpret_cast<void*>(&Hook_GetBattlegroundBracketByLevel));
            bool ok2 = g_hookById.Install(reinterpret_cast<void*>(&GetBattlegroundBracketById), reinterpret_cast<void*>(&Hook_GetBattlegroundBracketById));
            LOG_INFO("server.loading", "mod-coa-custom-rules: Active (brackets={}/{}, EoTS/IoC/RandomBG enabled, LFG & BG queue reveal + zero decline penalty)", ok1, ok2);
        }

        void OnShutdown() override
        {
            g_hookById.Remove();
            g_hookByLevel.Remove();
        }
    };

    class CoaCustomRulesServerScript : public ServerScript
    {
    public:
        CoaCustomRulesServerScript() : ServerScript("CoaCustomRulesServerScript") { }

        bool CanPacketSend(WorldSession* /*session*/, WorldPacket const& packet) override
        {
            // 1. Reveal actual rolled dungeon on LFG proposal popup
            // SMSG_LFG_PROPOSAL_UPDATE: [0..3] uint32 dungeonEntry, [4] uint8 state, [5..8] uint32 proposalId
            if (packet.GetOpcode() == SMSG_LFG_PROPOSAL_UPDATE && packet.size() >= 9)
            {
                uint8_t const* raw = packet.contents();
                uint32 proposalId = 0;
                std::memcpy(&proposalId, raw + 5, sizeof(uint32));

                auto it = sLFGMgr->ProposalsStore.find(proposalId);
                if (it != sLFGMgr->ProposalsStore.end() && it->second.dungeonId != 0)
                {
                    uint32 realEntry = sLFGMgr->GetLFGDungeonEntry(it->second.dungeonId);
                    if (realEntry != 0)
                    {
                        auto* mutableData = const_cast<uint8_t*>(raw);
                        std::memcpy(mutableData, &realEntry, sizeof(uint32));
                    }
                }
            }
            // 2. Reveal actual rolled Battleground when Random Battleground pops (STATUS_WAIT_JOIN = 2)
            // SMSG_BATTLEFIELD_STATUS: [6..9] uint32 bgTypeId, [22..25] uint32 statusId, [26..29] uint32 mapId
            else if (packet.GetOpcode() == SMSG_BATTLEFIELD_STATUS && packet.size() >= 30)
            {
                uint8_t const* raw = packet.contents();
                uint32 bgTypeId = 0;
                uint32 statusId = 0;
                uint32 mapId = 0;
                std::memcpy(&bgTypeId, raw + 6, sizeof(uint32));
                std::memcpy(&statusId, raw + 22, sizeof(uint32));
                std::memcpy(&mapId, raw + 26, sizeof(uint32));

                if (bgTypeId == 32 /* BATTLEGROUND_RB */ && statusId == 2 /* STATUS_WAIT_JOIN */)
                {
                    uint32 realBgTypeId = BgTypeIdFromMapId(mapId);
                    if (realBgTypeId != 0)
                    {
                        auto* mutableData = const_cast<uint8_t*>(raw);
                        std::memcpy(mutableData + 6, &realBgTypeId, sizeof(uint32));
                    }
                }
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
if (!player)
return;
// Remove LFG Random Dungeon Cooldown (71328) immediately on decline
if (player->HasAura(71328))
player->RemoveAurasDueToSpell(71328);
}
};
}
void Addmod_coa_custom_rulesScripts()
{
new CoaCustomRulesWorldScript();
new CoaCustomRulesServerScript();
new CoaCustomRulesPlayerScript();
}