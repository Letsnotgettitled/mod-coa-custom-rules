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
#include "Creature.h"
#include "DBCStores.h"
#include "DBCStructure.h"
#include "DatabaseEnv.h"
#include "DisableMgr.h"
#include "GameTime.h"
#include "Group.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "SpellAuras.h"
#include "ScriptMgr.h"
#include "ScriptedCreature.h"
#include "ScriptedGossip.h"
#include "WorldPacket.h"
#include "WorldSession.h"

namespace
{
    static const std::array<PvPDifficultyEntry, 24> sCustomCoABattlegroundBrackets =
    { {
        { 0, 0, 10, 19, 0 },
        { 0, 1, 20, 29, 0 },
        { 0, 2, 30, 39, 0 },
        { 0, 3, 40, 49, 0 },
        { 0, 4, 50, 59, 0 },
        { 0, 5, 60, 60, 0 },
        { 489, 0, 10, 19, 0 },
        { 489, 1, 20, 29, 0 },
        { 489, 2, 30, 39, 0 },
        { 489, 3, 40, 49, 0 },
        { 489, 4, 50, 59, 0 },
        { 489, 5, 60, 60, 0 },
        { 529, 0, 15, 19, 0 },
        { 529, 1, 20, 29, 0 },
        { 529, 2, 30, 39, 0 },
        { 529, 3, 40, 49, 0 },
        { 529, 4, 50, 59, 0 },
        { 529, 5, 60, 60, 0 },
        { 566, 0, 30, 39, 0 },
        { 566, 1, 40, 49, 0 },
        { 566, 2, 50, 59, 0 },
        { 566, 3, 60, 60, 0 },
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

    bool QueuePlayerOrGroupForBattleground(Player* player, BattlegroundTypeId bgTypeId)
    {
        if (!player)
            return false;

        auto it = g_bgRequeueUnlockTime.find(player->GetGUID().GetCounter());
        if (it != g_bgRequeueUnlockTime.end())
        {
            time_t now = GameTime::GetGameTime().count();
            if (now < it->second)
            {
                ChatHandler(player->GetSession()).PSendSysMessage("Please wait {} seconds before re-queueing for a battleground.", uint32(it->second - now));
                return false;
            }
            g_bgRequeueUnlockTime.erase(it);
        }

        Battleground* bg = sBattlegroundMgr->GetBattlegroundTemplate(bgTypeId);
        if (!bg)
        {
            ChatHandler(player->GetSession()).SendSysMessage("That battleground is currently unavailable.");
            return false;
        }

        if (player->GetLevel() < bg->GetMinLevel() || player->GetLevel() > bg->GetMaxLevel())
        {
            ChatHandler(player->GetSession()).PSendSysMessage("Your level must be between {} and {} to queue for this battleground.", bg->GetMinLevel(), bg->GetMaxLevel());
            return false;
        }

        PvPDifficultyEntry const* bracketEntry = GetBattlegroundBracketByLevel(bg->GetMapId(), player->GetLevel());
        if (!bracketEntry)
        {
            ChatHandler(player->GetSession()).SendSysMessage("No matching level bracket found for this battleground.");
            return false;
        }

        BattlegroundQueueTypeId bgQueueTypeId = BattlegroundMgr::BGQueueTypeId(bgTypeId, 0);
        if (player->InBattlegroundQueueForBattlegroundQueueType(bgQueueTypeId))
        {
            ChatHandler(player->GetSession()).SendSysMessage("You are already queued for this battleground.");
            return false;
        }

        if (!player->HasFreeBattlegroundQueueId())
        {
            ChatHandler(player->GetSession()).SendSysMessage("You are already in the maximum number of battleground queues.");
            return false;
        }

        BattlegroundQueue& bgQueue = sBattlegroundMgr->GetBattlegroundQueue(bgQueueTypeId);
        Group* grp = player->GetGroup();

        if (grp && !grp->isBGGroup() && !grp->isBFGroup())
        {
            // Clear any stale BG queue slots on party members so no bot blocks the group queue
            grp->DoForAllMembers([](Player* member)
            {
                for (uint8 slot = 0; slot < PLAYER_MAX_BATTLEGROUND_QUEUES; ++slot)
                {
                    BattlegroundQueueTypeId oldQ = member->GetBattlegroundQueueTypeId(slot);
                    if (oldQ != BATTLEGROUND_QUEUE_NONE)
                    {
                        sBattlegroundMgr->GetBattlegroundQueue(oldQ).RemovePlayer(member->GetGUID(), true);
                        member->RemoveBattlegroundQueueId(oldQ);
                    }
                }
            });

            GroupJoinBattlegroundResult err = grp->CanJoinBattlegroundQueue(bg, bgQueueTypeId, 0, bg->GetMaxPlayersPerTeam(), false, 0);
            if (err <= 0)
            {
                WorldPacket data;
                sBattlegroundMgr->BuildGroupJoinedBattlegroundPacket(&data, err);
                player->SendDirectMessage(&data);
                return false;
            }

            Player* leader = ObjectAccessor::FindConnectedPlayer(grp->GetLeaderGUID());
            if (!leader)
                leader = player;

            bool isPremade = (grp->GetMembersCount() >= bg->GetMinPlayersPerTeam() && bgTypeId != BATTLEGROUND_RB);
            GroupQueueInfo* ginfo = bgQueue.AddGroup(leader, grp, bgTypeId, bracketEntry, 0, false, isPremade, 0, 0);
            uint32 avgWaitTime = bgQueue.GetAverageQueueWaitTime(ginfo);

            grp->DoForAllMembers([bg, err, bgQueueTypeId, avgWaitTime](Player* member)
            {
                WorldPacket data;
                sBattlegroundMgr->BuildBattlegroundStatusPacket(&data, bg, member->AddBattlegroundQueueId(bgQueueTypeId), STATUS_WAIT_QUEUE, avgWaitTime, 0, 0, TEAM_NEUTRAL);
                member->SendDirectMessage(&data);

                sBattlegroundMgr->BuildGroupJoinedBattlegroundPacket(&data, err);
                member->SendDirectMessage(&data);

                sScriptMgr->OnPlayerJoinBG(member);
            });
        }
        else
        {
            GroupJoinBattlegroundResult err = GroupJoinBattlegroundResult(bg->GetBgTypeID());
            GroupQueueInfo* ginfo = bgQueue.AddGroup(player, nullptr, bgTypeId, bracketEntry, 0, false, false, 0, 0);
            uint32 avgWaitTime = bgQueue.GetAverageQueueWaitTime(ginfo);
            uint32 queueSlot = player->AddBattlegroundQueueId(bgQueueTypeId);

            WorldPacket data;
            sBattlegroundMgr->BuildBattlegroundStatusPacket(&data, bg, queueSlot, STATUS_WAIT_QUEUE, avgWaitTime, 0, 0, TEAM_NEUTRAL);
            player->SendDirectMessage(&data);

            sBattlegroundMgr->BuildGroupJoinedBattlegroundPacket(&data, err);
            player->SendDirectMessage(&data);

            sScriptMgr->OnPlayerJoinBG(player);
        }

        sBattlegroundMgr->ScheduleQueueUpdate(0, 0, bgQueueTypeId, bgTypeId, bracketEntry->GetBracketId());
        ChatHandler(player->GetSession()).PSendSysMessage("Queued for {}.", bg->GetName());
        return true;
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
class npc_grand_battlemaster : public CreatureScript
{
public:
npc_grand_battlemaster() : CreatureScript("npc_grand_battlemaster") { }
enum GossipActions
{
ACTION_QUEUE_WSG  = 1,
ACTION_QUEUE_AB   = 2,
ACTION_QUEUE_AV   = 3,
ACTION_QUEUE_EOTS = 4,
ACTION_QUEUE_RB   = 5
};
bool OnGossipHello(Player* player, Creature* creature) override
{
AddGossipItemFor(player, GOSSIP_ICON_BATTLE, "Queue for Random Battleground (Level 10-60)", GOSSIP_SENDER_MAIN, ACTION_QUEUE_RB);
AddGossipItemFor(player, GOSSIP_ICON_BATTLE, "Queue for Warsong Gulch (Level 10-60)", GOSSIP_SENDER_MAIN, ACTION_QUEUE_WSG);
AddGossipItemFor(player, GOSSIP_ICON_BATTLE, "Queue for Arathi Basin (Level 15-60)", GOSSIP_SENDER_MAIN, ACTION_QUEUE_AB);
AddGossipItemFor(player, GOSSIP_ICON_BATTLE, "Queue for Eye of the Storm (Level 30-60)", GOSSIP_SENDER_MAIN, ACTION_QUEUE_EOTS);
AddGossipItemFor(player, GOSSIP_ICON_BATTLE, "Queue for Alterac Valley (Level 50-60)", GOSSIP_SENDER_MAIN, ACTION_QUEUE_AV);
SendGossipMenuFor(player, DEFAULT_GOSSIP_MESSAGE, creature->GetGUID());
return true;
}
bool OnGossipSelect(Player* player, Creature* creature, uint32 sender, uint32 action) override
{
CloseGossipMenuFor(player);
switch (action)
{
case ACTION_QUEUE_RB:
QueuePlayerOrGroupForBattleground(player, BATTLEGROUND_RB);
break;
case ACTION_QUEUE_WSG:
QueuePlayerOrGroupForBattleground(player, BATTLEGROUND_WS);
break;
case ACTION_QUEUE_AB:
QueuePlayerOrGroupForBattleground(player, BATTLEGROUND_AB);
break;
case ACTION_QUEUE_EOTS:
QueuePlayerOrGroupForBattleground(player, BATTLEGROUND_EY);
break;
case ACTION_QUEUE_AV:
QueuePlayerOrGroupForBattleground(player, BATTLEGROUND_AV);
break;
default:
break;
}
return true;
}
};
class CoaCustomRulesWorldScript : public WorldScript
{
public:
CoaCustomRulesWorldScript() : WorldScript("CoaCustomRulesWorldScript") { }
void OnBeforeConfigLoad(bool reload) override
{
if (reload)
return;
// Enable Eye of the Storm (7) and Random Battleground (32); whitelist only AV (1), WSG (2), AB (3), EoTS (7)
WorldDatabase.DirectExecute("DELETE FROM disables WHERE sourceType = 3 AND entry IN (1, 2, 3, 7, 32)");
WorldDatabase.DirectExecute("INSERT IGNORE INTO disables (sourceType, entry, flags, params_0, params_1, comment) SELECT 3, ID, 0, '', '', CONCAT('Disabled by mod-coa-custom-rules: ', Comment) FROM battleground_template WHERE ID NOT IN (1, 2, 3, 7, 32) AND Comment NOT LIKE '%Arena%'");
// Align battleground_template MinLvl, MaxLvl (1-60 only), and equalize Weight = 10
WorldDatabase.DirectExecute("UPDATE battleground_template SET MinLvl = 50, MaxLvl = 60, Weight = 10 WHERE ID = 1");
WorldDatabase.DirectExecute("UPDATE battleground_template SET MinLvl = 10, MaxLvl = 60, Weight = 10 WHERE ID = 2");
WorldDatabase.DirectExecute("UPDATE battleground_template SET MinLvl = 15, MaxLvl = 60, Weight = 10 WHERE ID = 3");
WorldDatabase.DirectExecute("UPDATE battleground_template SET MinLvl = 30, MaxLvl = 60, Weight = 10 WHERE ID = 7");
WorldDatabase.DirectExecute("UPDATE battleground_template SET MinLvl = 10, MaxLvl = 60, Weight = 10 WHERE ID = 32");
// Ensure Grand Battlemaster (990001) template, model, and all 10 capital city spawns exist
WorldDatabase.DirectExecute("REPLACE INTO `creature_template` (`entry`, `name`, `subname`, `minlevel`, `maxlevel`, `faction`, `npcflag`, `ScriptName`) VALUES (990001, 'Grand Battlemaster', 'Battlegrounds', 60, 60, 35, 1, 'npc_grand_battlemaster')");
WorldDatabase.DirectExecute("REPLACE INTO creature_template_model (CreatureID, Idx, CreatureDisplayID, DisplayScale, Probability, VerifiedBuild) VALUES (990001, 0, 1438, 1.0, 1.0, 12340)");
WorldDatabase.DirectExecute("REPLACE INTO creature (guid, id, map, spawnMask, phaseMask, position_x, position_y, position_z, orientation, spawntimesecs, curhealth, curmana, Comment) VALUES "
"(12150020, 990001, 0, 1, 1, -8828.56, 634.566, 94.5674, 3.87315, 300, 33, 0, 'Grand Battlemaster - Stormwind'),"
"(12150021, 990001, 0, 1, 1, -4897.38, -958.333, 501.453, 2.84737, 300, 33, 0, 'Grand Battlemaster - Ironforge'),"
"(12150022, 990001, 1, 1, 1, 9945.78, 2273.98, 1341.39, 1.50948, 300, 33, 0, 'Grand Battlemaster - Darnassus'),"
"(12150023, 990001, 530, 1, 1, -3926.77, -11630.8, -138.341, 2.14414, 300, 33, 0, 'Grand Battlemaster - Exodar'),"
"(12150024, 990001, 1, 1, 1, 1581.61, -4411.66, 7.63988, 2.66482, 300, 33, 0, 'Grand Battlemaster - Orgrimmar'),"
"(12150025, 990001, 0, 1, 1, 1556.4, 247.279, -43.1027, 6.13256, 300, 33, 0, 'Grand Battlemaster - Undercity'),"
"(12150026, 990001, 1, 1, 1, -1243.28, 84.7392, 129.033, 2.18326, 300, 33, 0, 'Grand Battlemaster - Thunder Bluff'),"
"(12150027, 990001, 530, 1, 1, 9494.66, -7270.14, 14.3307, 4.90029, 300, 33, 0, 'Grand Battlemaster - Silvermoon'),"
"(12150033, 990001, 530, 1, 1, -1858.09, 5439.47, -10.4635, 4.06674, 300, 33, 0, 'Grand Battlemaster - Shattrath'),"
"(12150034, 990001, 571, 1, 1, 5810.37, 642.986, 647.536, 3.75509, 300, 33, 0, 'Grand Battlemaster - Dalaran')");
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
LOG_INFO("server.loading", "mod-coa-custom-rules: Active (brackets={}/{}, 1-60 only, Grand Battlemaster 990001 spawned in 10 cities)", ok1, ok2);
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

            // Cap Battleground Deserter (26013) to 5 minutes (300,000 ms) instead of 15 minutes
            if (Aura* deserter = player->GetAura(26013))
            {
                if (deserter->GetDuration() > 300000)
                {
                    deserter->SetMaxDuration(300000);
                    deserter->SetDuration(300000);
                    deserter->SetNeedClientUpdateForTargets();
                }
            }
        }
    };
}

void Addmod_coa_custom_rulesScripts()
{
    new npc_grand_battlemaster();
    new CoaCustomRulesWorldScript();
    new CoaCustomRulesServerScript();
    new CoaCustomRulesPlayerScript();
}