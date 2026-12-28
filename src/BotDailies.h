/*
 * mod-tofubots-adjustments (Tofu Worldview): what other parts ask about the job Dailies.
 */

#ifndef TOFUBOTS_DAILIES_H
#define TOFUBOTS_DAILIES_H

class Player;

namespace TofuBots::Dailies
{
    // A healer on the job Dailies: it heals and never attacks, whatever its stance or an attack order says. In a vehicle it fires as every bot. Any thread.
    bool HealsOnly(Player* bot);
}

#endif
