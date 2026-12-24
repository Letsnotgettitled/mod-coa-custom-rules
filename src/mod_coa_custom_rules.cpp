#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <array>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "Log.h"

#define private public
#include "LFGMgr.h"
#include "BattlegroundMgr.h"
#undef private

#include "Battleground.h"
#include "BattlegroundQueue.h"
#include "Chat.h"
#include "DBCStores.h"
#include "DBCStructure.h"
#include "DatabaseEnv.h"
#include "DisableMgr.h"
#include "GameTime.h"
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

    std::unordered_map<uint32, time_t> g_bgRequeueUnlockTime;
    constexpr time_t BG_DECLINE_COOLDOWN_SEC = 20;

    void RemoveGroupFromAllBgQueuesAndCloseEmptyBg(Player* leaderOrPlayer)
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

        // Collect any invited waiting BG instances before removing players so empty ones can be closed
        std::vector<std::pair<uint32, BattlegroundTypeId>> invitedBgs;
        for (Player* member : members)
        {
            for (uint8 slot = 0; slot < PLAYER_MAX_BATTLEGROUND_QUEUES; ++slot)
            {
                BattlegroundQueueTypeId qType = member->GetBattlegroundQueueTypeId(slot);
                if (qType == BATTLEGROUND_QUEUE_NONE)
                    continue;

                BattlegroundQueue& bgQueue = sBattlegroundMgr->GetBattlegroundQueue(qType);
                GroupQueueInfo ginfo;
                if (bgQueue.GetPlayerGroupInfoData(member->GetGUID(), &ginfo) && ginfo.IsInvitedToBGInstanceGUID)
                    invitedBgs.emplace_back(ginfo.IsInvitedToBGInstanceGUID, ginfo.BgTypeId);

                bgQueue.RemovePlayer(member->GetGUID(), true);
                member->RemoveBattlegroundQueueId(qType);

                WorldPacket data;
                sBattlegroundMgr->BuildBattlegroundStatusPacket(&data, nullptr, slot, STATUS_NONE, 0, 0, 0, TEAM_NEUTRAL);
                member->SendDirectMessage(&data);
            }
        }

        // Close any waiting BG instance that still has zero active players inside so it does not re-pop
        for (auto const& pair : invitedBgs)
        {
            if (Battleground* bg = sBattlegroundMgr->GetBattleground(pair.first, pair.second))
            {
                if (bg->GetStatus() == STATUS_WAIT_JOIN && bg->GetPlayers().empty())
                    bg->EndBattleground(TEAM_NEUTRAL);
            }
        }

        g_bgRequeueUnlockTime[leaderOrPlayer->GetGUID().GetCounter()] = GameTime::GetGameTime().count() + BG_DECLINE_COOLDOWN_SEC;
    }

    void* ResolveImportTarget(void* fn)
    {
        uint8_t* p = reinterpret_cast<uint8_t*>(fn);
        for (int i = 0; i < 4 && p; ++i)
        {
            if (*(p + 0) == 0xFF && *(p + 1) == 0x25)
            {
                int32_t disp = 0;
                std::memcpy(&disp, p + 2, sizeof(disp));
                p = *reinterpret_cast<uint8_t**>(p + 6 + disp);
            }
            else if (*(p + 0) == 0xE9)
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
            *(target + 0) = 0xFF;
            *(target + 1) = 0x25;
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
            if (reload) return;
            WorldDatabase.DirectExecute("DELETE FROM `disables` WHERE `sourceType` = 3 AND `entry` IN (7, 32)");
            WorldDatabase.DirectExecute("INSERT IGNORE INTO `disables` (`sourceType`, `entry`, `flags`, `params_0`, `params_1`, `comment`) SELECT 3, `ID`, 0, '', '', CONCAT('Disabled by mod-coa-custom-rules: ', `Comment`) FROM `battleground_template` WHERE `ID` NOT IN (1, 2, 3, 7, 32) AND `Comment` NOT LIKE '%Arena%'");
            WorldDatabase.DirectExecute("UPDATE `battleground_template` SET `MinLvl` = 50, `MaxLvl` = 60 WHERE `ID` = 1");
            WorldDatabase.DirectExecute("UPDATE `battleground_template` SET `MinLvl` = 10, `MaxLvl` = 60 WHERE `ID` = 2");
            WorldDatabase.DirectExecute("UPDATE `battleground_template` SET `MinLvl` = 15, `MaxLvl` = 60 WHERE `ID` = 3");
            WorldDatabase.DirectExecute("UPDATE `battleground_template` SET `MinLvl` = 30, `MaxLvl` = 60 WHERE `ID` = 7");
            WorldDatabase.DirectExecute("UPDATE `battleground_template` SET `MinLvl` = 10, `MaxLvl` = 60 WHERE `ID` = 32");
        }

        void OnStartup() override
        {
            bool ok1 = g_hookByLevel.Install(reinterpret_cast<void*>(&GetBattlegroundBracketByLevel), reinterpret_cast<void*>(&Hook_GetBattlegroundBracketByLevel));
            bool ok2 = g_hookById.Install(reinterpret_cast<void*>(&GetBattlegroundBracketById), reinterpret_cast<void*>(&Hook_GetBattlegroundBracketById));
            sDisableMgr->LoadDisables();
            sBattlegroundMgr->LoadBattlegroundTemplates();
            auto syncRange = [](BattlegroundTypeId id, uint32 minLvl, uint32 maxLvl) { if (Battleground* bg = sBattlegroundMgr->GetBattlegroundTemplate(id)) bg->SetLevelRange(minLvl, maxLvl); };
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

        bool CanPacketSend(WorldSession* session, WorldPacket const& packet) override
        {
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
                        if (BattlegroundTemplate const* tmpl = sBattlegroundMgr->GetBattlegroundTemplateByMapId(mapId))
                        {
                            uint32 realBgTypeId = uint32(tmpl->Id);
                            if (realBgTypeId != 0 && realBgTypeId != BATTLEGROUND_RB)
                            {
                                auto* mutableData = const_cast<uint8_t*>(packet.contents());
                                std::memcpy(mutableData + bgTypeOffset, &realBgTypeId, sizeof(uint32));
                            }
                        }
                    }
                }
            }
            return true;
        }

        bool CanPacketReceive(WorldSession* session, WorldPacket const& packet) override
        {
            if (!session || !session->GetPlayer())
                return true;

            Player* player = session->GetPlayer();

            if (packet.GetOpcode() == CMSG_BATTLEMASTER_JOIN)
            {
                auto it = g_bgRequeueUnlockTime.find(player->GetGUID().GetCounter());
                if (it != g_bgRequeueUnlockTime.end())
                {
                    time_t now = GameTime::GetGameTime().count();
                    if (now < it->second)
                    {
                        ChatHandler(session).PSendSysMessage("Please wait {} seconds before re-queueing for a battleground.", uint32(it->second - now));
                        return false;
                    }
                    g_bgRequeueUnlockTime.erase(it);
                }
            }
            else if (packet.GetOpcode() == CMSG_BATTLEFIELD_PORT && packet.size() >= 9)
            {
                uint8_t const* raw = packet.contents();
                uint8 arenaType = *(raw + 0);
                uint8 unk2 = *(raw + 1);
                uint32 bgTypeId = 0;
                uint16 unk = 0;
                std::memcpy(&bgTypeId, raw + 2, sizeof(uint32));
                std::memcpy(&unk, raw + 6, sizeof(uint16));
                uint8 action = *(raw + 8);

                if (action == 0)
                {
                    RemoveGroupFromAllBgQueuesAndCloseEmptyBg(player);
                    return false;
                }

                if (action == 1 && player->InBattlegroundQueueForBattlegroundQueueType(BATTLEGROUND_QUEUE_RB) && bgTypeId != BATTLEGROUND_RB)
                {
                    WorldPacket rewritten(CMSG_BATTLEFIELD_PORT, 9);
                    rewritten << uint8(arenaType);
                    rewritten << uint8(unk2);
                    rewritten << uint32(BATTLEGROUND_RB);
                    rewritten << uint16(unk);
                    rewritten << uint8(1);
                    session->HandleBattleFieldPortOpcode(rewritten);
                    return false;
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
