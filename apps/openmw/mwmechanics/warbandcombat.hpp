#ifndef GAME_MWMECHANICS_WARBANDCOMBAT_H
#define GAME_MWMECHANICS_WARBANDCOMBAT_H

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>

#include <components/esm3/loadweap.hpp>
#include <components/settings/values.hpp>

#include "weapontype.hpp"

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

    // Warband Movement is its own setting: its stamina and speed values, a floor on running
    // speed, and sprinting.
    inline bool movement()
    {
        return Settings::game().mBrutalEnabled && Settings::game().mWarbandMovement;
    }

    // Warband Combat Balancing: blows that connect land, and the weapon, agility and fatigue rules below.
    inline bool balancing()
    {
        return enabled() && Settings::game().mMeleeContactAlwaysHits;
    }

    constexpr float shieldMinFatigue = 0.1f; // share of full fatigue needed to raise or use a shield
    constexpr float kickMinFatigue = 0.2f;
    constexpr float minSwingSeconds = 0.1f;

    // Agility from 50 to 100 takes up to a quarter off what swinging a weapon costs.
    inline float agilityFatigueScale(float agility)
    {
        return balancing() ? 1.f - 0.25f * std::clamp((agility - 50.f) / 50.f, 0.f, 1.f) : 1.f;
    }

    // Agility from 100 to 300 takes up to 40% off the time of a windup or a swing.
    inline float agilityTimeScale(float agility)
    {
        return 1.f - 0.4f * std::clamp((agility - 100.f) / 200.f, 0.f, 1.f);
    }

    // Weapon skill from 20 to 100 takes up to half off what attacking with it costs.
    inline float skillFatigueScale(float skill)
    {
        return balancing() ? 1.f - 0.5f * std::clamp((skill - 20.f) / 80.f, 0.f, 1.f) : 1.f;
    }

    inline float windupSeconds(
        bool shortBlade, float weight, float strength, float fatigueShare, float agility, float skill)
    {
        float seconds = shortBlade ? 0.4f : 0.5f;
        // A weapon heavier than the arm is strong winds up that many times slower.
        if (weight > strength)
            seconds *= weight / std::max(strength, 1.f);
        // Weapon skill from 50 to 100 takes up to half off the windup.
        seconds *= 1.f - 0.5f * std::clamp((skill - 50.f) / 50.f, 0.f, 1.f);
        // Below 40% fatigue the windup slows, to 90% slower with none left.
        seconds *= 1.f + 0.9f * std::clamp((0.4f - fatigueShare) / 0.4f, 0.f, 1.f);
        return std::max(minSwingSeconds, seconds * agilityTimeScale(agility));
    }

    inline float swingSeconds(bool shortBlade, float skill, float agility)
    {
        // Weapon skill from 25 to 100 takes up to half off the swing.
        const float seconds = (shortBlade ? 0.4f : 0.5f) * (1.f - 0.5f * std::clamp((skill - 25.f) / 75.f, 0.f, 1.f));
        return std::max(minSwingSeconds, seconds * agilityTimeScale(agility));
    }

    // What stopping a blow on the shield costs: its damage, less up to 75% for Block from 25 to 100.
    inline float shieldDrain(float damage, float blockSkill)
    {
        return std::max(0.f, damage) * (1.f - 0.75f * std::clamp((blockSkill - 25.f) / 75.f, 0.f, 1.f));
    }

    // A game setting's value, or the one Warband Movement puts in its place.
    inline float movementValue(float vanilla, float warband)
    {
        return movement() ? warband : vanilla;
    }

    // Running is never slower than at this Speed; sprinting adds the bonus on top.
    constexpr float runSpeedFloor = 60.f;
    constexpr float sprintSpeedBonus = 100.f;
    // How long after a swing's hit key the weapon can still strike.
    constexpr float bladeFollowTime = 0.15f;
    // How far beyond its weapon's length an NPC closes to, so that the swing arrives.
    constexpr float bladeArmReach = 35.f;
    // A sneaking run moves at this share of an upright run.
    constexpr float sneakRunShare = 0.7f;
    constexpr float sneakRunStepCap = 2.5f;
    // Added unseen to the player's Sneak while crouched still, or at a sneaking walk.
    constexpr int sneakStillBonus = 40;
    constexpr int sneakWalkBonus = 20;
    // NPCs sprint to close a gap to their opponent wider than this.
    constexpr float npcSprintDistance = 600.f;
    // Sprinting tires this many times as fast as running.
    constexpr float sprintFatigueFactor = 4.f;
    // The importer lengthens Warband's walking stride by this much (convert.py WALK_STRIDE).
    constexpr float walkStrideStretch = 1.25f;

    // Spears and staves, which Warband lets a fighter pair with a shield.
    inline bool polearm(int weaponType)
    {
        return weaponType == ESM::Weapon::SpearTwoWide || weaponType == ESM::Weapon::BluntTwoWide;
    }

    inline bool occupiesBothHands(int weaponType)
    {
        return (getWeaponType(weaponType)->mFlags & ESM::WeaponType::TwoHanded) && !(enabled() && polearm(weaponType));
    }

    // Attack and block directions come from the view moving like a gamepad stick: it is pushed by
    // the mouse and springs back to the middle, so only a quick or strong flick reaches far enough
    // to choose a direction. Slow looking around leaves the direction alone.
    constexpr float flickThreshold = 0.07f; // radians, at 100% sensitivity
    constexpr float stickReturn = 0.07f; // seconds
    // How far the other axis must lead before a swing turns from vertical to horizontal or back.
    constexpr float axisLead = 1.35f;

    struct LookStick
    {
        float mYaw = 0.f; // > 0 is right
        float mPitch = 0.f; // > 0 is down

        Direction update(float yaw, float pitch, float duration, Direction previous)
        {
            const float sensitivity = Settings::game().mWarbandAttackSensitivity / 100.f;
            const float threshold = flickThreshold / sensitivity;
            const float decay = std::exp(-std::max(duration, 0.f) / stickReturn);
            mYaw *= decay;
            mPitch *= decay;
            // A flick back the other way starts from the middle, so it answers at once.
            if (mYaw * yaw + mPitch * pitch < 0.f && std::hypot(yaw, pitch) > threshold / 4)
                mYaw = mPitch = 0.f;
            mYaw += yaw;
            mPitch += pitch;
            const float length = std::hypot(mYaw, mPitch);
            if (length < threshold)
                return previous;
            const float rim = threshold * 1.5f;
            if (length > rim)
            {
                mYaw *= rim / length;
                mPitch *= rim / length;
            }
            const bool wasVertical = previous == Up || previous == Down;
            const bool horizontal = wasVertical ? std::abs(mYaw) > std::abs(mPitch) * axisLead
                                                : std::abs(mYaw) * axisLead > std::abs(mPitch);
            if (horizontal)
                return mYaw > 0.f ? Right : Left;
            return mPitch < 0.f ? Up : Down;
        }
    };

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
