/*
 * mod-tofubots-adjustments (Tofu Worldview): families and one-way shares, which say whose characters a player may bring along as bots.
 */

#ifndef TOFUBOTS_FAMILY_H
#define TOFUBOTS_FAMILY_H

#include "ObjectGuid.h"

#include <unordered_set>

class Player;

namespace TofuBots::Family
{
    // Whether an account may use another account's characters: they are in a family together, or the owner shares with it. Any thread.
    bool MayUse(uint32 owner, uint32 user);

    // Every account that shares a family with this one, without itself. World thread, as everything below.
    std::unordered_set<uint32> AccountsWith(uint32 account);

    // The accounts that share their characters one way with this one.
    std::unordered_set<uint32> SharedWith(uint32 user);

    // Asks the account of a character to share its characters one way with the player. Tells the player what happened.
    void AskToUse(Player* player, ObjectGuid character);
}

#endif
