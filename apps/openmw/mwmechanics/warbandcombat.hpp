#ifndef GAME_MWMECHANICS_WARBANDCOMBAT_H
#define GAME_MWMECHANICS_WARBANDCOMBAT_H

#include <cmath>
#include <string>
#include <string_view>

#include <components/settings/values.hpp>

// Four-direction melee in the style of Mount & Blade: Warband. The look input
// picks the direction of an attack or a block; a weapon block stops only the
// matching direction, a shield stops all of them.
namespace MWMechanics::Warband
{
    enum Direction : int
    {
        Up = 0, // overhead attack, or the block against it
        Down, // thrust
        Left,
        Right,
        AnySide, // a horizontal attack whose side the animation does not show
        Unaimed, // creature attacks and the like: any guard stops them
    };

    inline bool enabled()
    {
        return Settings::game().mBrutalEnabled && Settings::game().mWarbandCombat;
    }

    // yaw > 0 is looking right, pitch > 0 is looking down. A still view keeps
    // the previous direction.
    inline Direction directionFromLook(float yaw, float pitch, Direction previous)
    {
        if (std::hypot(yaw, pitch) < 0.004f)
            return previous;
        if (std::abs(yaw) > std::abs(pitch))
            return yaw > 0.f ? Right : Left;
        return pitch < 0.f ? Up : Down;
    }

    // The block that stops an attack.
    inline Direction counter(Direction attack)
    {
        switch (attack)
        {
            case Up:
            case Down:
                return attack;
            case Right:
                return Left;
            case Left:
                return Right;
            default:
                return Left;
        }
    }

    // Animation group of a raised guard. `twoHanded` is the weapon's short group ("2c" or "2w"),
    // empty for a one-handed weapon.
    inline std::string guardGroup(int block, bool shield, std::string_view twoHanded)
    {
        if (shield)
            return "warbandshield";
        const char* side = block == Up ? "up" : block == Down ? "down" : block == Right ? "right" : "left";
        return std::string("warbandblock") + side + std::string(twoHanded);
    }

    // Both directions are named by the side of their owner. Fighters face each
    // other, so a swing from the attacker's right arrives on the defender's left.
    inline bool blocks(Direction block, Direction attack)
    {
        switch (attack)
        {
            case Up:
                return block == Up;
            case Down:
                return block == Down;
            case Left:
                return block == Right;
            case Right:
                return block == Left;
            case AnySide:
                return block == Left || block == Right;
            case Unaimed:
                return true;
        }
        return false;
    }
}

#endif
