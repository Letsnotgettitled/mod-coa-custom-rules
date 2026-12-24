# mod-coa-custom-rules

Custom AzerothCore / Chronicles of Ascension (CoA) server module built with **Google AI (Gemini)** for **1–60 progression realms**.

## What This Module Does

### 1. Custom 1–60 PvP Brackets
Overrides the default battleground level brackets strictly for levels **1–60** (nothing above level 60):
* **Random Battleground (Map 0):** `10–19`, `20–29`, `30–39`, `40–49`, `50–59`, `60`
* **Warsong Gulch (Map 489):** `10–19`, `20–29`, `30–39`, `40–49`, `50–59`, `60`
* **Arathi Basin (Map 529):** `15–19`, `20–29`, `30–39`, `40–49`, `50–59`, `60`
* **Eye of the Storm (Map 566):** `30–39`, `40–49`, `50–59`, `60` (automatically re-enabled)
* **Alterac Valley (Map 30):** `50–59`, `60`
* **Pool Whitelist & Equal Weights:** Keeps **Isle of Conquest**, **Wintergrasp**, and seasonal/unimplemented battleground variants disabled while setting equal weights (`10`) across **WSG**, **AB**, **EoTS**, and **AV**.

### 2. Grand Battlemaster NPC in All 10 Major Cities
Automatically creates and spawns **Grand Battlemaster (`entry 990001`)** next to the quest boards / hubs in all 10 major cities (**Stormwind, Ironforge, Darnassus, Exodar, Orgrimmar, Undercity, Thunder Bluff, Silvermoon, Shattrath, and Dalaran**), allowing solo players and groups/bots to queue directly for:
* **Random Battleground (`10–60`)**
* **Warsong Gulch (`10–60`)**
* **Arathi Basin (`15–60`)**
* **Eye of the Storm (`30–60`)**
* **Alterac Valley (`50–60`)**

### 3. Random Dungeon Finder (LFG) & Random Battleground Reveal + Decline Rules
* **Dungeon Reveal & Zero LFG Penalty:** Replaces the generic Random Dungeon popup with the exact rolled dungeon name and immediately clears the LFG random dungeon cooldown (`71328`) when declining.
* **Battleground Reveal & Group Queue Cleanup:** Replaces the generic `"Random Battleground"` invite popup with the exact rolled battleground name (**Warsong Gulch**, **Arathi Basin**, **Eye of the Storm**, or **Alterac Valley**).
* **Zero PvP Deserter + 20-Second Re-Queue Cooldown:** Declining a battleground invite (`Leave Queue`) removes the player and their entire group/bots from all active battleground queues, closes the empty waiting battleground instance so it does not re-pop, and applies a **20-second** cooldown before re-queueing so bots and the server are not overwhelmed. Leaving an active battleground caps the Deserter debuff (26013) to **5 minutes** instead of 15 minutes.

## Installation (CoA Server Manager)
1. Open **CoA Server Manager** -> **Modules**.
2. Paste `https://github.com/Letsnotgettitled/mod-coa-custom-rules` and click **Build & Install**.
3. Restart `worldserver`.