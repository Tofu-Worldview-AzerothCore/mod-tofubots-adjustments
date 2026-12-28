# mod-tofubots-adjustments

Makes the bots a player brings into their group keep up like real party members.

<!-- screenshot: A player and their bots taking off together from a flight master (docs/mod-tofubots-adjustments.png) -->

- Bots match their owner's mount or druid form and follow them on flight paths.
- Bots share and sync quests, use quest items, and ride quest vehicles on command.
- Bots fish, gather, train and craft professions, and revive dead party members.
- Players share characters as bots through account sharing and account families, with consent in game.
- Bot replies are folded into one line in a Playerbots chat channel instead of a whisper each.

## Install

Clone into `modules/` of your AzerothCore source, re-run CMake, and rebuild. Copy `conf/mod_tofubots_adjustments.conf.dist` to `mod_tofubots_adjustments.conf`.

Requires the [Tofu Worldview fork of mod-playerbots](https://github.com/Tofu-Worldview-AzerothCore/mod-tofu-playerbots) and [mod-tofu-quest-shelf](https://github.com/Tofu-Worldview-AzerothCore/mod-tofu-quest-shelf).

MIT License. Part of [Tofu Worldview](https://github.com/Tofu-Worldview-AzerothCore).
