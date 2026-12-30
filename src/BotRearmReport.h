/*
 * mod-tofubots-adjustments (Tofu Worldview): one report for the bots of a master that put their weapons back on, after a fishing pole, a profession tool, or a lance.
 */

#ifndef TOFUBOTS_REARM_REPORT_H
#define TOFUBOTS_REARM_REPORT_H

#include "Define.h"

#include <string>

class Item;
class Player;

namespace TofuBots::RearmReport
{
    // The bot is about to put its weapons back on: its master's report waits for it, PENDING_LIMIT_MS at most. Again and again is fine. Does nothing for a bot that is no client player's own. Bot's thread.
    void Begin(Player* bot);

    // How it ended. detail: said in parentheses after the name; reason: why its weapons are not all back. Without a Begin the bot joins now. Bot's thread.
    void Done(Player* bot, std::string const& detail = "");
    void Failed(Player* bot, std::string const& reason);

    // The bot has a use for the pole or lance again before it put it away: the report no longer waits for it. Any thread.
    void Drop(Player* bot);

    // Stunned, disarmed, or casting: the core refuses a weapon swap now, so the caller tries again later. Bot's thread.
    bool MustWait(Player* bot);

    // Why this item from the bags did not go into the weapon slot. Bot's thread.
    std::string Why(Player* bot, Item* item, uint8 slot);
}

#endif
