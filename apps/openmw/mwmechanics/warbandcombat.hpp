#ifndef GAME_MWMECHANICS_WARBANDCOMBAT_H
#define GAME_MWMECHANICS_WARBANDCOMBAT_H

#include <cmath>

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
