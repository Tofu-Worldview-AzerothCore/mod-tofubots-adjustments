/*
 * mod-tofubots-adjustments (Tofu Worldview): families, the accounts whose characters may be brought along as each other's bots.
 */

#ifndef TOFUBOTS_FAMILY_H
#define TOFUBOTS_FAMILY_H

#include "ObjectGuid.h"

#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

class Player;

namespace TofuBots::Family
{
    // Whether two different accounts are in a family together. Any thread.
    bool Shares(uint32 account, uint32 other);

    // Every account that shares a family with this one, without itself. World thread, as everything below.
    std::unordered_set<uint32> AccountsWith(uint32 account);

    // The families this account founded, by name: the ones it can ask others into.
    std::vector<std::string> FoundedBy(uint32 account);

    // Asks the account of a character to join a family of the player's, or a new one without a name. Tells the player what happened.
    void Ask(Player* player, ObjectGuid character, std::string_view family);
}

#endif
