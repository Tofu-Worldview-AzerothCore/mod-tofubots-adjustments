/*
 * How a vehicle gun has to be aimed to land a shot on a point. A player's client works this out and sends the launch pitch and speed with the cast; a bot has no client, so its shots need it from here. Without them the core measures the shot as an ordinary spell: it applies the spell's range (10 to 70 yards for most guns) and flies the missile at Spell.dbc's speed.
 *
 * The numbers are SpellMissile.dbc of the 3.3.5a client (build 12340), which the core does not load, for every spell with the target TARGET_DEST_TRAJ (89) in Spell.dbc: launch pitch (radians), launch speed (yards per second), gravity (yards per second squared), and flight time (seconds, 0 = no limit). No game headers, so tests/vehicle_aim_test.cpp runs without a server.
 */

#ifndef TOFUBOTS_VEHICLE_AIM_H
#define TOFUBOTS_VEHICLE_AIM_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>

namespace TofuBots::VehicleAim
{
    struct Gun
    {
        std::uint32_t spellId;
        float pitchLow;
        float pitchHigh;
        float speedLow;
        float speedHigh;
        float gravity;
        float maxSeconds;
    };

    // Sorted by spell ID.
    inline constexpr Gun GUNS[] =
    {
        {6139, 0.7854f, 0.7854f, 0.0f, 40.0f, 19.29f, 0.0f}, // Blink
        {6544, 0.7854f, 0.7854f, 22.0f, 22.0f, 19.29f, 3.0f}, // Heroic Leap
        {44862, 0.6981f, 0.8727f, 10.0f, 120.0f, 19.29f, 0.0f}, // Frost Blast
        {45745, 0.6981f, 0.8727f, 10.0f, 120.0f, 19.29f, 0.0f}, // Warsong Mini-gun
        {47434, 0.0f, 0.0f, 75.0f, 75.0f, 0.0f, 1.15f}, // Big Blue
        {47478, 0.6981f, 0.8727f, 30.0f, 40.0f, 19.29f, 0.0f}, // Frost Wyrm Breath (Trajectory Test)
        {47792, 0.6981f, 0.8727f, 30.0f, 40.0f, 19.29f, 0.0f}, // Throw Passenger
        {47801, -0.2618f, 0.7854f, 10.0f, 120.0f, 19.29f, 0.0f}, // Hurl Boulder
        {47937, 0.3491f, 0.8727f, 10.0f, 120.0f, 19.29f, 0.0f}, // Frost Blast
        {48034, 0.6981f, 0.8727f, 30.0f, 40.0f, 19.29f, 0.0f}, // Destroy Wintergarde Structure
        {48211, 0.6981f, 0.8727f, 50.0f, 50.0f, 19.29f, 0.0f}, // Blight Bomb
        {48430, 0.6981f, 0.8727f, 30.0f, 40.0f, 19.29f, 0.0f}, // Throw Bone Boulder
        {48619, 0.6981f, 0.8727f, 120.0f, 120.0f, 19.29f, 0.0f}, // Flame Breath
        {48766, 0.5236f, 0.5236f, 120.0f, 120.0f, 1.0f, 0.5f}, // Frost Breath
        {49190, 0.6981f, 0.8727f, 10.0f, 120.0f, 19.29f, 0.0f}, // 7th Legion Chain Gun
        {49195, 0.6981f, 0.8727f, 10.0f, 120.0f, 19.29f, 0.0f}, // Copy of 7th Legion Chain Gun
        {49315, -0.3491f, 0.8727f, 30.0f, 40.0f, 19.29f, 0.0f}, // Ice Cannon
        {49685, -0.4363f, -2.094f, 10.0f, 120.0f, 19.29f, 5.0f}, // Bomb
        {49692, 0.0f, 0.0f, 50.0f, 50.0f, 0.0f, 4.0f}, // Front Cannon
        {49761, 0.0f, 0.5236f, 30.0f, 40.0f, 9.0f, 0.0f}, // Rocket-Propelled Goblin Grenade
        {49814, -0.6981f, -1.047f, 30.0f, 40.0f, 19.29f, 0.0f}, // Air Mine
        {49839, 0.0f, 0.8727f, 15.0f, 20.0f, 19.29f, 0.0f}, // Proximity Mines
        {49872, -0.2618f, 0.6981f, 35.0f, 40.0f, 19.29f, 0.0f}, // Rocket Blast
        {50025, -0.2618f, 1.571f, 45.0f, 45.0f, 30.0f, 0.0f}, // Plague Barrel
        {50516, 0.0f, 0.0f, 30.0f, 30.0f, 0.0f, 1.0f}, // Typhoon
        {50649, 0.6981f, 0.8727f, 10.0f, 120.0f, 19.29f, 0.0f}, // Pattymac Destructible Missile
        {50672, 0.5236f, 1.309f, 10.0f, 120.0f, 19.29f, 0.0f}, // The Demoralizer
        {50896, 0.5236f, 1.571f, 65.0f, 65.0f, 30.0f, 0.0f}, // Hurl Boulder
        {51362, -0.2618f, 1.571f, 65.0f, 65.0f, 30.0f, 0.0f}, // Fire Cannon
        {51421, -0.5236f, 1.571f, 90.0f, 90.0f, 30.0f, 0.0f}, // Fire Cannon
        {52044, 0.5236f, 0.5236f, 7.0f, 28.0f, 19.29f, 0.0f}, // JumpChargeFacingTest
        {52153, 0.3491f, 0.5236f, 10.0f, 16.0f, 19.29f, 0.0f}, // Rain of Darkness
        {52176, 0.6981f, 0.8727f, 10.0f, 120.0f, 19.29f, 0.0f}, // Dan's Test Mini-Gun
        {52201, 0.0f, 0.0f, 30.0f, 40.0f, 0.0f, 2.0f}, // Gundam Shot
        {52202, 0.0f, 0.6981f, 20.0f, 30.0f, -4.9f, 2.0f}, // Gundam Shot
        {52338, -0.2618f, 1.571f, 60.0f, 60.0f, 30.0f, 0.0f}, // Hurl Boulder
        {52435, 0.6981f, 0.8727f, 60.0f, 70.0f, 19.29f, 0.0f}, // Scarlet Cannon
        {53114, -0.7854f, 0.1745f, 80.0f, 80.0f, 19.29f, 0.0f}, // Frozen Deathbolt
        {53223, 0.0f, 0.0f, 30.0f, 30.0f, 0.0f, 1.0f}, // Typhoon
        {53225, 0.0f, 0.0f, 30.0f, 30.0f, 0.0f, 1.0f}, // Typhoon
        {53226, 0.0f, 0.0f, 30.0f, 30.0f, 0.0f, 1.0f}, // Typhoon
        {53420, -0.7854f, -0.7854f, 0.0f, 40.0f, 9.8f, 0.0f}, // Napalm
        {54294, 0.6981f, 1.396f, 10.0f, 120.0f, 19.28f, 0.0f}, // Dan's Test Dummy Traj
        {54381, -0.3491f, 1.571f, 50.0f, 55.48f, 6.29f, 0.0f}, // Flaming Arrow
        {54384, 0.3491f, 0.3491f, 30.0f, 30.0f, 19.29f, 0.0f}, // Medium Shot
        {54405, -0.3491f, 1.571f, 50.0f, 55.48f, 6.29f, 0.0f}, // Practice Arrow
        {54905, 0.7854f, 0.7854f, 19.0f, 19.0f, 19.29f, 0.0f}, // Jump Jets
        {55812, 0.0f, 0.0f, 50.0f, 55.48f, 9.29f, 0.0f}, // Flaming Harpoon
        {55987, -0.7854f, 0.1745f, 80.0f, 80.0f, 19.29f, 0.0f}, // Engulfing Fireball
        {56570, 0.0f, 0.0f, 75.0f, 75.0f, 0.0f, 3.0f}, // Rapid-Fire Harpoon
        {56686, 0.2618f, 0.2618f, 60.0f, 60.0f, 19.29f, 0.0f}, // Time Snap
        {57375, 0.0f, 0.8727f, 15.0f, 20.0f, 19.29f, 0.0f}, // Land Mines
        {57382, 0.6981f, 0.8727f, 60.0f, 70.0f, 19.29f, 0.0f}, // Argent Cannon
        {57385, 0.0f, 0.0f, 100.0f, 100.0f, 0.0f, 1.5f}, // Argent Cannon
        {57412, 0.0f, 0.0f, 50.0f, 50.0f, 0.0f, 1.2f}, // Reckoning Bomb
        {57606, -0.2618f, 1.571f, 45.0f, 45.0f, 30.0f, 0.0f}, // Plague Barrel
        {57609, -0.2618f, 1.047f, 65.0f, 65.0f, 40.0f, 0.0f}, // Fire Cannon
        {57618, 0.5236f, 1.571f, 65.0f, 65.0f, 30.0f, 0.0f}, // Hurl Boulder
        {59059, 0.0f, 0.0f, 30.0f, 30.0f, 25.29f, 90.0f}, // Launch Bomb
        {59622, 0.0f, 0.0f, 90.0f, 90.0f, 0.0f, 1.5f}, // Anti-Air Rocket
        {59733, 0.0f, 1.571f, 30.0f, 40.0f, 19.29f, 0.0f}, // Hurl Boulder
        {59880, 0.0f, 0.0f, 50.0f, 55.48f, 5.0f, 6.0f}, // Suppression Charge
        {60287, 0.0f, 0.0f, 90.0f, 90.0f, 0.0f, 1.5f}, // Anti-Air Rocket
        {60783, 0.6981f, 0.8727f, 30.0f, 40.0f, 19.29f, 0.0f}, // Jump South
        {61384, 0.0f, 0.0f, 30.0f, 30.0f, 0.0f, 1.0f}, // Typhoon
        {62306, 0.5236f, 1.571f, 65.0f, 65.0f, 30.0f, 0.0f}, // Hurl Boulder
        {62324, 0.5236f, 1.571f, 25.0f, 90.0f, 19.29f, 0.0f}, // Throw Passenger
        {62358, -0.2618f, 1.047f, 65.0f, 65.0f, 40.0f, 0.0f}, // Fire Cannon
        {62359, -0.5236f, 1.047f, 120.0f, 120.0f, 0.0f, 2.0f}, // Anti-Air Rocket
        {62368, 0.8727f, 0.8727f, 30.0f, 40.0f, 19.29f, 0.0f}, // cdubinten
        {62394, 0.5236f, 1.047f, 65.0f, 65.0f, 40.0f, 0.0f}, // Flame Cannon
        {62490, 0.5236f, 1.571f, 65.0f, 65.0f, 30.0f, 0.0f}, // Hurl Pyrite Barrel
        {62634, 0.0f, 1.571f, 20.0f, 90.0f, 19.0f, 0.0f}, // Mortar
        {62645, 0.08727f, 0.08727f, 90.0f, 90.0f, 80.0f, 0.0f}, // Shock Grenade
        {63045, -0.2618f, 1.047f, 65.0f, 65.0f, 40.0f, 0.0f}, // Harpoon Mortar
        {63507, 0.0f, 0.0f, 100.0f, 100.0f, 0.0f, 1.0f}, // Blightbeast Bane
        {64693, 0.5236f, 1.047f, 65.0f, 65.0f, 40.0f, 0.0f}, // Flame Cannon
        {64979, -0.5236f, 1.047f, 120.0f, 120.0f, 0.0f, 2.0f}, // Anti-Air Rocket
        {66186, -0.2618f, 1.571f, 60.0f, 60.0f, 30.0f, 0.0f}, // Napalm
        {66218, 0.6981f, 0.8727f, 60.0f, 60.0f, 19.4f, 0.0f}, // Launch
        {66456, 0.8727f, 0.8727f, 65.0f, 65.0f, 19.29f, 0.0f}, // Glaive Throw
        {66518, -0.2618f, 1.571f, 90.0f, 90.0f, 30.0f, 0.0f}, // Airship Cannon
        {66529, -0.2618f, 1.571f, 90.0f, 90.0f, 30.0f, 0.0f}, // Airship Cannon
        {66541, -0.2618f, 0.7854f, 35.0f, 45.0f, 19.29f, 0.0f}, // Incendiary Rocket
        {67034, 0.8727f, 0.8727f, 65.0f, 65.0f, 19.29f, 0.0f}, // Glaive Throw
        {67200, 0.8727f, 0.8727f, 65.0f, 65.0f, 19.29f, 0.0f}, // Blade Salvo
        {67440, -0.2618f, 1.571f, 60.0f, 60.0f, 30.0f, 0.0f}, // Hurl Boulder
        {67452, -0.2618f, 0.7854f, 35.0f, 45.0f, 19.29f, 0.0f}, // Rocket Blast
        {67461, -0.2618f, 1.047f, 65.0f, 65.0f, 40.0f, 0.0f}, // Fire Cannon
        {68068, -0.2618f, 1.571f, 60.0f, 60.0f, 30.0f, 0.0f}, // Hurl Boulder
        {68169, -0.2618f, 0.7854f, 35.0f, 45.0f, 19.29f, 0.0f}, // Incendiary Rocket
        {68170, -0.2618f, 0.7854f, 35.0f, 45.0f, 19.29f, 0.0f}, // Rocket Blast
        {68825, -0.2618f, 1.571f, 90.0f, 90.0f, 30.0f, 0.0f}, // Airship Cannon
        {68826, 0.8727f, 0.8727f, 65.0f, 65.0f, 19.29f, 0.0f}, // Glaive Throw
        {68827, 0.8727f, 0.8727f, 65.0f, 65.0f, 19.29f, 0.0f}, // Glaive Throw
        {68829, 0.8727f, 0.8727f, 65.0f, 65.0f, 19.29f, 0.0f}, // Blade Salvo
        {68832, -0.2618f, 1.571f, 60.0f, 60.0f, 30.0f, 0.0f}, // Napalm
        {69399, -0.2618f, 1.571f, 90.0f, 90.0f, 30.0f, 0.0f}, // Cannon Blast
        {69401, -0.2618f, 1.571f, 90.0f, 90.0f, 30.0f, 0.0f}, // Incinerating Blast
        {69495, -0.2618f, 1.571f, 90.0f, 90.0f, 30.0f, 0.0f}, // Airship Cannon
        {69505, -0.2618f, 1.047f, 65.0f, 65.0f, 40.0f, 0.0f}, // Fire Cannon
        {70172, -0.2618f, 1.571f, 90.0f, 90.0f, 30.0f, 0.0f}, // Cannon Blast
        {70174, -0.2618f, 1.571f, 90.0f, 90.0f, 30.0f, 0.0f}, // Incinerating Blast
    };

    inline Gun const* FindGun(std::uint32_t spellId)
    {
        Gun const* const last = std::end(GUNS);
        Gun const* const gun = std::lower_bound(std::begin(GUNS), last, spellId, [](Gun const& entry, std::uint32_t id) { return entry.spellId < id; });
        return gun != last && gun->spellId == spellId ? gun : nullptr;
    }

    struct Arc
    {
        float pitch = 0.0f;
        float speed = 0.0f;
    };

    enum class Aim
    {
        Hits,
        OutOfReach, // no pitch carries the shot that far, or it burns out on the way
        BadAngle    // it would reach, but the gun cannot be pitched that way
    };

    // The arc from the gun to a point flatDistance away and heightDifference above it (negative: below). The flat arc is taken before the high one, as it arrives sooner.
    inline Aim Solve(Gun const& gun, float flatDistance, float heightDifference, Arc& arc)
    {
        constexpr double STEEPEST = 1.5; // the core refuses a pitch of 90 degrees
        constexpr double SLACK = 0.001;
        double const d = std::max(static_cast<double>(flatDistance), 0.5);
        double const h = heightDifference;
        double const g = gun.gravity;
        double const low = std::max(static_cast<double>(std::min(gun.pitchLow, gun.pitchHigh)), -STEEPEST);
        double const high = std::min(static_cast<double>(std::max(gun.pitchLow, gun.pitchHigh)), STEEPEST);
        // One fixed pitch in the data is the pitch the missile leaves a freely turned gun with, not a limit on where it can shoot.
        bool const freePitch = high - low < 0.01;

        auto const fits = [&](double pitch) { return std::fabs(pitch) <= STEEPEST && (freePitch || (pitch >= low - SLACK && pitch <= high + SLACK)); };
        auto const take = [&](double pitch, double speed)
        {
            if (gun.maxSeconds > 0.0f && d / (speed * std::cos(pitch)) > gun.maxSeconds)
                return Aim::OutOfReach;
            arc.pitch = static_cast<float>(pitch);
            arc.speed = static_cast<float>(speed);
            return Aim::Hits;
        };

        double const speed = gun.speedHigh;
        if (g <= 0.0)
        {
            double const pitch = std::atan2(h, d);
            return fits(pitch) ? take(pitch, speed) : Aim::BadAngle;
        }

        double const v2 = speed * speed;
        double const root = v2 * v2 - g * (g * d * d + 2.0 * h * v2);
        if (root < 0.0)
            return Aim::OutOfReach;
        double const flat = std::atan((v2 - std::sqrt(root)) / (g * d));
        if (fits(flat))
            return take(flat, speed);
        double const lob = std::atan((v2 + std::sqrt(root)) / (g * d));
        if (fits(lob))
            return take(lob, speed);

        // A gun whose shot can be made weaker: the speed that lands it at the middle of its pitch.
        if (gun.speedHigh > gun.speedLow)
        {
            double const pitch = (low + high) / 2.0;
            double const rise = d * std::tan(pitch) - h;
            if (rise > 0.0)
            {
                double const weaker = std::sqrt(g * d * d / (2.0 * rise)) / std::cos(pitch);
                if (weaker >= std::max(static_cast<double>(gun.speedLow), 1.0) && weaker <= speed)
                    return take(pitch, weaker);
            }
        }
        return Aim::BadAngle;
    }
}

#endif
