#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <array>
#include <cstring>
#include <vector>

#include "Log.h"

// Expose LFGMgr::ProposalsStore & BattlegroundMgr::LoadBattlegroundTemplates cleanly
#define private public
#include "LFGMgr.h"
#include "BattlegroundMgr.h"
#undef private

#include "Battleground.h"
#include "BattlegroundQueue.h"
#include "DBCStores.h"
#include "DBCStructure.h"
#include "DatabaseEnv.h"
#include "DisableMgr.h"
#include "Group.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "WorldPacket.h"
#include "WorldSession.h"

namespace
{
    // Strictly 1-60 brackets only (nothing above level 60)
    static const std::array<PvPDifficultyEntry, 24> sCustomCoABattlegroundBrackets =
    { {
        // Random Battleground (Map 0): 10-19, 20-29, 30-39, 40-49, 50-59, 60
        { 0, 0, 10, 19, 0 },
        { 0, 1, 20, 29, 0 },
        { 0, 2, 30, 39, 0 },
        { 0, 3, 40, 49, 0 },
        { 0, 4, 50, 59, 0 },
        { 0, 5, 60, 60, 0 },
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
        { 30, 2, 60, 60, 0 }
    } };

    uint32 BgTypeIdFromMapId(uint32 mapId)
    {
        switch (mapId)
        {
            case 30:  return 1; // BATTLEGROUND_AV
            case 489: return 2; // BATTLEGROUND_WS
            case 529: return 3; // BATTLEGROUND_AB
            case 566: return 7; // BATTLEGROUND_EY (Eye of the Storm)
            default:  return 0;
        }
    }

    void RemoveGroupFromAllBgQueues(Player* leaderOrPlayer)
    {
        if (!leaderOrPlayer)
            return;

        std::vector<Player*> members;
        if (Group* grp = leaderOrPlayer->GetGroup())
        {
            for (GroupReference* itr = grp->GetFirstMember(); itr != nullptr; itr = itr->next())
                if (Player* member = itr->GetSource())
                    members.push_back(member);
        }
        else
        {
            members.push_back(leaderOrPlayer);
        }

        for (Player* member : members)
        {
            for (uint8 slot = 0; slot < PLAYER_MAX_BATTLEGROUND_QUEUES; ++slot)
            {
                BattlegroundQueueTypeId qType = member->GetBattlegroundQueueTypeId(slot);
                if (qType == BATTLEGROUND_QUEUE_NONE)
                    continue;

                BattlegroundQueue& bgQueue = sBattlegroundMgr->GetBattlegroundQueue(qType);
                bgQueue.RemovePlayer(member->GetGUID(), true);
                member->RemoveBattlegroundQueueId(qType);

                WorldPacket data;
                sBattlegroundMgr->BuildBattlegroundStatusPacket(&data, nullptr, slot, STATUS_NONE, 0, 0, 0, TEAM_NEUTRAL);
                member->SendDirectMessage(&data);
            }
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

            // Enable Eye of the Storm (7) and Random Battleground (32), while keeping Isle of Conquest (30) disabled
            WorldDatabase.DirectExecute("DELETE FROM `disables` WHERE `sourceType` = 3 AND `entry` IN (7, 32)");
            WorldDatabase.DirectExecute("REPLACE INTO `disables` (`sourceType`, `entry`, `flags`, `params_0`, `params_1`, `comment`) VALUES (3, 30, 0, '', '', 'Disable Isle of Conquest')");

            // Align battleground_template MinLvl & MaxLvl strictly to 1-60 brackets
            WorldDatabase.DirectExecute("UPDATE `battleground_template` SET `MinLvl` = 50, `MaxLvl` = 60 WHERE `ID` = 1");  // AV: 50-59, 60
            WorldDatabase.DirectExecute("UPDATE `battleground_template` SET `MinLvl` = 10, `MaxLvl` = 60 WHERE `ID` = 2");  // WSG: 10-60
            WorldDatabase.DirectExecute("UPDATE `battleground_template` SET `MinLvl` = 15, `MaxLvl` = 60 WHERE `ID` = 3");  // AB: 15-60
            WorldDatabase.DirectExecute("UPDATE `battleground_template` SET `MinLvl` = 30, `MaxLvl` = 60 WHERE `ID` = 7");  // EoTS: 30-60
            WorldDatabase.DirectExecute("UPDATE `battleground_template` SET `MinLvl` = 10, `MaxLvl` = 60 WHERE `ID` = 32"); // Random BG: 10-60
        }

        void OnStartup() override
        {
            bool ok1 = g_hookByLevel.Install(reinterpret_cast<void*>(&GetBattlegroundBracketByLevel), reinterpret_cast<void*>(&Hook_GetBattlegroundBracketByLevel));
            bool ok2 = g_hookById.Install(reinterpret_cast<void*>(&GetBattlegroundBracketById), reinterpret_cast<void*>(&Hook_GetBattlegroundBracketById));

            sDisableMgr->LoadDisables();
            sBattlegroundMgr->LoadBattlegroundTemplates();

            auto syncRange = [](BattlegroundTypeId id, uint32 minLvl, uint32 maxLvl)
            {
                if (Battleground* bg = sBattlegroundMgr->GetBattlegroundTemplate(id))
                    bg->SetLevelRange(minLvl, maxLvl);
            };
            syncRange(BATTLEGROUND_AV, 50, 60);
            syncRange(BATTLEGROUND_WS, 10, 60);
            syncRange(BATTLEGROUND_AB, 15, 60);
            syncRange(BATTLEGROUND_EY, 30, 60);
            syncRange(BATTLEGROUND_RB, 10, 60);

            LOG_INFO("server.loading", "mod-coa-custom-rules: Active (brackets={}/{}, 1-60 only, EoTS/RB enabled, IoC disabled)", ok1, ok2);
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
        CoaCustomRulesServerScript() : ServerScript("CoaCustomRulesServerScript", { SERVERHOOK_CAN_PACKET_SEND, SERVERHOOK_CAN_PACKET_RECEIVE }) { }

        bool CanPacketSend(WorldSession* /*session*/, WorldPacket const& packet) override
        {
            // 1. Reveal actual rolled dungeon on LFG proposal popup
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
// 2. Reveal actual rolled Battleground when Random Battleground pops
else if (packet.GetOpcode() == SMSG_BATTLEFIELD_STATUS && packet.size() >= 27)
{
WorldPacket copy(packet);
copy.rpos(0);
uint32 queueSlot = 0;
uint8 arenaType = 0;
uint8 isArena = 0;
uint32 bgTypeId = 0;
uint16 unk = 0;
uint8 minLvl = 0;
uint8 maxLvl = 0;
uint32 clientInstId = 0;
uint8 isRated = 0;
uint32 statusId = 0;
uint32 mapId = 0;
copy >> queueSlot >> arenaType >> isArena;
size_t bgTypeOffset = copy.rpos();
copy >> bgTypeId >> unk >> minLvl >> maxLvl >> clientInstId >> isRated >> statusId;
if (statusId == STATUS_WAIT_JOIN && copy.rpos() + 4 <= copy.size())
{
copy >> mapId;
if (bgTypeId == BATTLEGROUND_RB)
{
uint32 realBgTypeId = BgTypeIdFromMapId(mapId);
if (realBgTypeId != 0)
{
auto* mutableData = const_cast<uint8_t*>(packet.contents());
std::memcpy(mutableData + bgTypeOffset, &realBgTypeId, sizeof(uint32));
}
}
}
}
return true;
}
bool CanPacketReceive(WorldSession* session, WorldPacket& packet) override
{
if (packet.GetOpcode() == CMSG_BATTLEFIELD_PORT && packet.size() >= 9 && session && session->GetPlayer())
{
Player* player = session->GetPlayer();
uint8_t* raw = const_cast<uint8_t*>(packet.contents());
uint8 action = raw[8];
// Leaving queue (action == 0): remove player AND entire group/bots from ALL battleground queues cleanly
if (action == 0)
{
RemoveGroupFromAllBgQueues(player);
return false;
}
// Accepting queue (action == 1): translate revealed bgTypeId back to BATTLEGROUND_RB (32) if queued via Random BG
if (player->InBattlegroundQueueForBattlegroundQueueType(BATTLEGROUND_QUEUE_RB))
{
uint32 bgTypeId = 0;
std::memcpy(&bgTypeId, raw + 2, sizeof(uint32));
if (bgTypeId == 1 || bgTypeId == 2 || bgTypeId == 3 || bgTypeId == 7)
{
uint32 rbId = BATTLEGROUND_RB;
std::memcpy(raw + 2, &rbId, sizeof(uint32));
}
}
}
return true;
}
};
class CoaCustomRulesPlayerScript : public PlayerScript
{
public:
CoaCustomRulesPlayerScript() : PlayerScript("CoaCustomRulesPlayerScript", { PLAYERHOOK_ON_AFTER_UPDATE }) { }
void OnPlayerAfterUpdate(Player* player, uint32) override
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