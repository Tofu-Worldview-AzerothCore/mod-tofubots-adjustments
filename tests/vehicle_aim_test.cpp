/*
 * Checks the vehicle gun solver (src/BotVehicleAim.h): every arc it returns is flown step by step and has to land on the point, inside the gun's limits. No server needed:
 *   g++ -std=c++20 -Wall -Wextra -Isrc tests/vehicle_aim_test.cpp -o /tmp/vehicle_aim_test && /tmp/vehicle_aim_test
 */

#include "BotVehicleAim.h"

#include <cstdio>

using namespace TofuBots::VehicleAim;

namespace
{
    int failures = 0;

    void Check(bool ok, char const* what, std::uint32_t spellId, float d, float h)
    {
        if (ok)
            return;
        ++failures;
        std::printf("FAIL %s: spell %u at %.0f yd, height %.0f\n", what, spellId, d, h);
    }

    void Expect(std::uint32_t spellId, float d, float h, Aim wanted)
    {
        Arc arc;
        Gun const* gun = FindGun(spellId);
        Check(gun && Solve(*gun, d, h, arc) == wanted, "expected result", spellId, d, h);
    }
}

int main()
{
    int hits = 0;
    for (std::size_t i = 1; i < std::size(GUNS); ++i)
        Check(GUNS[i - 1].spellId < GUNS[i].spellId, "table order", GUNS[i].spellId, 0.0f, 0.0f);

    for (Gun const& gun : GUNS)
    {
        Check(FindGun(gun.spellId) == &gun, "lookup", gun.spellId, 0.0f, 0.0f);
        for (float d = 1.0f; d <= 300.0f; d += 3.0f)
            for (float h = -60.0f; h <= 60.0f; h += 10.0f)
            {
                Arc arc;
                if (Solve(gun, d, h, arc) != Aim::Hits)
                    continue;
                ++hits;
                // Newton's second law in small steps, independent of the closed form.
                double const step = 0.01;
                double x = 0.0, z = 0.0, vz = arc.speed * std::sin(arc.pitch);
                double const vx = arc.speed * std::cos(arc.pitch);
                double const fall = std::max(gun.gravity, 0.0f);
                while (x + vx * step < d)
                {
                    x += vx * step;
                    z += vz * step - fall * step * step / 2.0;
                    vz -= fall * step;
                }
                double const rest = (d - x) / vx;
                z += vz * rest - fall * rest * rest / 2.0;
                Check(std::fabs(z - h) < 0.1, "lands on the point", gun.spellId, d, h);
                Check(arc.speed >= 1.0f && arc.speed <= gun.speedHigh + 0.01f && std::fabs(arc.pitch) < 1.5708f, "core accepts the arc", gun.spellId, d, h);
            }
    }

    // Wintergrasp: siege turret, tower cannon, demolisher, catapult. Flat reach is speed squared over gravity.
    Expect(57609, 12.0f, 0.0f, Aim::Hits);
    Expect(57609, 105.0f, 0.0f, Aim::Hits);
    Expect(57609, 107.0f, 0.0f, Aim::OutOfReach);
    Expect(51421, 150.0f, -20.0f, Aim::Hits);
    Expect(50896, 20.0f, 0.0f, Aim::Hits); // cannot aim below 30 degrees, so it lobs
    Expect(50896, 145.0f, 0.0f, Aim::OutOfReach);
    Expect(57606, 65.0f, 0.0f, Aim::Hits);
    Expect(57606, 70.0f, 0.0f, Aim::OutOfReach);
    // A turret cannot be pitched straight down.
    Expect(57609, 5.0f, -60.0f, Aim::BadAngle);
    // A rocket without gravity burns out after 1.5 s at 90 yards a second.
    Expect(59622, 130.0f, 0.0f, Aim::Hits);
    Expect(59622, 140.0f, 0.0f, Aim::OutOfReach);

    Check(FindGun(54109) == nullptr, "Ram is no gun", 54109, 0.0f, 0.0f);
    std::printf("%zu guns, %d arcs flown, %d failure(s)\n", std::size(GUNS), hits, failures);
    return failures ? 1 : 0;
}
