/*
 * mod-tofubots-adjustments (Tofu Worldview): account sharing and account families, which say whose characters a player may bring along as bots.
 */

#ifndef TOFUBOTS_FAMILY_H
#define TOFUBOTS_FAMILY_H

#include "ObjectGuid.h"

#include <unordered_set>

class Player;

namespace TofuBots::Family
{
    // Whether an account may use another account's characters: they share accounts, or are in a family together. Any thread.
    bool MayUse(uint32 owner, uint32 user);

    // Every account that shares a family with this one, without itself. World thread, as everything below.
    std::unordered_set<uint32> AccountsWith(uint32 account);

    // Every account in account sharing with this one.
    std::unordered_set<uint32> SharedWith(uint32 account);

    // Tells the player how to ask for account sharing with the account of a character that is not his to use, and has TofuBot offer it. Asks nobody by itself, because a yes opens the player's own account too.
    void Suggest(Player* player, ObjectGuid character);
}

#endif
