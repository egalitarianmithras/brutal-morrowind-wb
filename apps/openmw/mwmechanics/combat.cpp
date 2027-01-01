
#include "combat.hpp"
#include "weapontype.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <set>
#include <sstream>
#include <vector>

#include <components/debug/debuglog.hpp>
#include <components/misc/constants.hpp>
#include <components/misc/rng.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/vfs/manager.hpp>
#include <components/vfs/recursivedirectoryiterator.hpp>
#include <components/misc/strings/lower.hpp>
#include <components/settings/values.hpp>

#include <components/sceneutil/positionattitudetransform.hpp>

#include <components/esm3/loadlock.hpp>
#include <components/esm3/loadprob.hpp>
#include <components/esm3/loadench.hpp>
#include <components/esm3/loadmgef.hpp>
#include <components/esm3/loadsoun.hpp>

#include "../mwmechanics/brutaloptions.hpp"
#include "../mwmechanics/warbandcombat.hpp"
#include "../mwbase/dialoguemanager.hpp"
#include "../mwbase/environment.hpp"
#include "../mwbase/luamanager.hpp"
#include "../mwbase/mechanicsmanager.hpp"
#include "../mwbase/scriptmanager.hpp"
#include "../mwbase/soundmanager.hpp"
#include "../mwbase/windowmanager.hpp"
#include "../mwbase/world.hpp"
#include "../mwphysics/creaturerig.hpp"
#include "../mwphysics/raycasting.hpp"
#include "../mwrender/animation.hpp"
#include "../mwrender/npcanimation.hpp"
#include "../mwrender/npcguardik.hpp"

#include "../mwworld/cellstore.hpp"
#include "../mwworld/class.hpp"
#include "../mwworld/datetimemanager.hpp"
#include "../mwworld/esmstore.hpp"
#include "../mwworld/globals.hpp"
#include "../mwworld/inventorystore.hpp"
#include "../mwworld/worldmodel.hpp"

#include "actorutil.hpp"
#include "difficultyscaling.hpp"
#include "movement.hpp"
#include "npcstats.hpp"
#include "pathfinding.hpp"
#include "spellcasting.hpp"
#include "spellresistance.hpp"
#include "spellutil.hpp"

namespace
{
    float signedAngleRadians(const osg::Vec3f& v1, const osg::Vec3f& v2, const osg::Vec3f& normal)
    {
        return std::atan2(normal * (v1 ^ v2), v1 * v2);
    }
}

namespace MWMechanics
{
    namespace
    {
        bool isBelowWoundedThreshold(const MWWorld::Ptr& actor)
        {
            if (actor.isEmpty() || !actor.getClass().isActor())
                return false;
            const CreatureStats& stats = actor.getClass().getCreatureStats(actor);
            if (stats.isDead())
                return false;
            const float health = stats.getHealth().getCurrent();
            const float maximum = stats.getHealth().getModified();
            return maximum > 0.f && health > 0.f
                && health < Settings::game().mBrutalNpcWoundedHealthFraction * maximum;
        }
    }

    bool isBrutalWoundedNpc(const MWWorld::Ptr& actor)
    {
        if (!Settings::game().mBrutalWoundedNpcs || actor.isEmpty() || !actor.getClass().isNpc()
            || actor == getPlayer())
            return false;
        return isBelowWoundedThreshold(actor);
    }

    bool isBrutalClinchProtected(const MWWorld::Ptr& actor)
    {
        return !actor.isEmpty() && actor.getClass().isNpc()
            && !actor.getClass().getCreatureStats(actor).mBrutalClinchOpponent.ptrOrEmpty().isEmpty();
    }

    void recordBrutalNpcHealthLoss(const MWWorld::Ptr& actor, float previousHealth)
    {
        const auto& game = Settings::game();
        if (!game.mBrutalNpcFlee || actor == getPlayer() || !actor.getClass().isNpc())
            return;
        auto& stats = actor.getClass().getCreatureStats(actor);
        const auto& health = stats.getHealth();
        const float current = health.getCurrent();
        if (stats.isDead() || !stats.getAiSequence().isInCombat() || current <= 0.f || current >= previousHealth
            || current >= game.mBrutalNpcFleeHealthFraction * health.getModified())
            return;
        const double now = MWBase::Environment::get().getWorld()->getTimeManager()->getSimulationTime();
        if (now >= stats.mBrutalFleeUntil)
            stats.mBrutalFleeUntil = now + game.mBrutalNpcFleeTime;
    }

    bool canCompressLethalMagic(const MWWorld::Ptr& target)
    {
        if (!Settings::game().mBrutalRagdoll || target.isEmpty() || !target.isInCell() || !target.getClass().isActor())
            return false;
        if (target == getPlayer())
            return false;
        if (target.getType() != ESM::REC_NPC_ && !MWPhysics::findCreatureRig(target))
            return false;
        const auto& stats = target.getClass().getCreatureStats(target);
        if (stats.isDead() || stats.mBrutalBackstabVictim || isBrutalClinchProtected(target))
            return false;
        const ESM::RefId& script = target.getClass().getScript(target);
        if (!script.empty()
            && MWBase::Environment::get().getScriptManager()->protectsHealthThresholds(
                script, target.getCellRef().getRefId()))
            return false;
        return true;
    }

    bool isHealthDamageMagicEffect(ESM::RefId effectId)
    {
        return effectId == ESM::MagicEffect::FireDamage
            || effectId == ESM::MagicEffect::ShockDamage
            || effectId == ESM::MagicEffect::FrostDamage
            || effectId == ESM::MagicEffect::DamageHealth
            || effectId == ESM::MagicEffect::Poison
            || effectId == ESM::MagicEffect::AbsorbHealth
            || effectId == ESM::MagicEffect::DrainHealth
            || effectId == ESM::MagicEffect::SunDamage;
    }

    void attributeLethalMagicKill(
        const MWWorld::Ptr& victim, const MWWorld::Ptr& fallbackAttacker, bool exactAttacker)
    {
        if (victim.isEmpty() || !victim.getClass().isActor())
            return;
        if (exactAttacker && !fallbackAttacker.isEmpty() && fallbackAttacker.getClass().isActor())
        {
            if (fallbackAttacker.getClass().isNpc() && fallbackAttacker.getClass().getNpcStats(fallbackAttacker).isWerewolf())
                fallbackAttacker.getClass().getNpcStats(fallbackAttacker).addWerewolfKill();
            MWBase::Environment::get().getMechanicsManager()->actorKilled(victim, fallbackAttacker);
            return;
        }
        const auto& stats = victim.getClass().getCreatureStats(victim);
        const MWWorld::Ptr player = getPlayer();
        std::set<MWWorld::Ptr> playerFollowers;
        MWBase::Environment::get().getMechanicsManager()->getActorsSidingWith(player, playerFollowers);

        bool credited = false;
        for (const ActiveSpells::ActiveSpellParams& spell : stats.getActiveSpells())
        {
            const MWWorld::Ptr caster = MWBase::Environment::get().getWorldModel()->getPtr(spell.getCaster());
            if (caster.isEmpty())
                continue;
            bool hasDamage = false;
            for (const auto& effect : spell.getEffects())
            {
                if (isHealthDamageMagicEffect(effect.mEffectId))
                {
                    hasDamage = true;
                    break;
                }
            }
            if (!hasDamage)
                continue;
            if (caster.getClass().isNpc() && caster.getClass().getNpcStats(caster).isWerewolf())
                caster.getClass().getNpcStats(caster).addWerewolfKill();
            if (caster == player || playerFollowers.find(caster) != playerFollowers.end())
            {
                MWBase::Environment::get().getMechanicsManager()->actorKilled(victim, player);
                credited = true;
                break;
            }
        }
        if (!credited && !fallbackAttacker.isEmpty() && fallbackAttacker.getClass().isActor())
        {
            if (fallbackAttacker.getClass().isNpc() && fallbackAttacker.getClass().getNpcStats(fallbackAttacker).isWerewolf())
                fallbackAttacker.getClass().getNpcStats(fallbackAttacker).addWerewolfKill();
            MWBase::Environment::get().getMechanicsManager()->actorKilled(victim, fallbackAttacker);
        }
    }

    BrutalLethalMagicResult compressLethalMagicDamage(
        const MWWorld::Ptr& target, float windowSeconds, const MWWorld::Ptr& fallbackAttacker)
    {
        BrutalLethalMagicResult result;
        if (windowSeconds <= 0.f || !canCompressLethalMagic(target))
            return result;

        auto& stats = target.getClass().getCreatureStats(target);
        const float healthBefore = stats.getHealth().getCurrent();
        if (healthBefore <= 0.f)
            return result;
        const float maxHealth = std::max(healthBefore, stats.getHealth().getModified());

        MWBase::World* world = MWBase::Environment::get().getWorld();
        const bool inExterior = target.getCell()->isExterior() || target.getCell()->isQuasiExterior();
        float sunDamageScale = 0.f;
        if (inExterior)
        {
            const float sunRisen = world->getSunPercentage();
            static const float fMagicSunBlockedMult
                = world->getStore().get<ESM::GameSetting>().find("fMagicSunBlockedMult")->mValue.getFloat();
            sunDamageScale = std::clamp(
                std::max(world->getSunVisibility() * sunRisen, fMagicSunBlockedMult * sunRisen), 0.f, 1.f);
        }

        struct RateEntry
        {
            float mRate = 0.f; // HP/s (negative = damage, positive = restore)
            float mEnd = 0.f; // seconds remaining clamped to windowSeconds
            ESM::RefId mEffectId;
            ESM::RefNum mCaster;
        };
        struct StepEntry
        {
            float mTime = 0.f;
            float mDelta = 0.f; // discrete HP restore on DrainHealth expiry
        };

        std::vector<RateEntry> rates;
        std::vector<StepEntry> steps;
        std::vector<float> times{ 0.f, windowSeconds };
        bool hasDamage = false;
        bool hasNonPoisonDamage = false;
        bool hasExplosiveElement = false;

        for (const ActiveSpells::ActiveSpellParams& spell : stats.getActiveSpells())
        {
            const bool isTemporary = spell.hasFlag(ESM::ActiveSpells::Flag_Temporary);
            const bool affectsBase = spell.hasFlag(ESM::ActiveSpells::Flag_AffectsBaseValues);
            const MWWorld::Ptr spellCaster = spell.getCaster().isSet()
                ? MWBase::Environment::get().getWorldModel()->getPtr(spell.getCaster())
                : MWWorld::Ptr();
            const bool canScaleCaster
                = !spellCaster.isEmpty() && spellCaster != target && spellCaster.getClass().isActor();
            for (const ESM::ActiveEffect& effect : spell.getEffects())
            {
                if (effect.mFlags & ESM::ActiveEffect::Flag_Invalid)
                    continue;
                // Expiring Fortify Health changes both current and maximum health.
                // Let the native stat lifecycle resolve this boundary before predicting.
                if (effect.mEffectId == ESM::MagicEffect::FortifyHealth && isTemporary
                    && (effect.mFlags & ESM::ActiveEffect::Flag_Applied) && effect.mMagnitude > 0.f
                    && effect.mTimeLeft > 0.f && effect.mTimeLeft < windowSeconds)
                    return result;
                if (effect.mEffectId == ESM::MagicEffect::DrainHealth)
                {
                    if (isTemporary && (effect.mFlags & ESM::ActiveEffect::Flag_Applied)
                        && effect.mTimeLeft > 0.f && effect.mTimeLeft < windowSeconds && effect.mMagnitude > 0.f)
                    {
                        steps.push_back({ effect.mTimeLeft, effect.mMagnitude });
                        times.push_back(effect.mTimeLeft);
                    }
                    continue;
                }
                if (isTemporary && (effect.mDuration == 0.f || effect.mTimeLeft <= 0.f))
                    continue;

                const float end = isTemporary ? std::min(effect.mTimeLeft, windowSeconds) : windowSeconds;
                if (end <= 0.f)
                    continue;

                // Native periodic effects re-roll each tick. A mean roll is not
                // proof of a lethal future: use the weakest damage / strongest heal.
                const float magnitude = effect.mEffectId == ESM::MagicEffect::RestoreHealth
                    ? effect.mMaxMagnitude : effect.mMinMagnitude;
                if (magnitude <= 0.f)
                    continue;

                if (effect.mEffectId == ESM::MagicEffect::RestoreHealth)
                {
                    rates.push_back({ magnitude, end, effect.mEffectId, spell.getCaster() });
                    if (end < windowSeconds)
                        times.push_back(end);
                    continue;
                }

                float dmgRate = 0.f;
                if (effect.mEffectId == ESM::MagicEffect::FireDamage
                    || effect.mEffectId == ESM::MagicEffect::ShockDamage
                    || effect.mEffectId == ESM::MagicEffect::FrostDamage
                    || effect.mEffectId == ESM::MagicEffect::DamageHealth
                    || effect.mEffectId == ESM::MagicEffect::Poison
                    || effect.mEffectId == ESM::MagicEffect::AbsorbHealth)
                {
                    const bool scale = canScaleCaster
                        && (!affectsBase || effect.mEffectId == ESM::MagicEffect::AbsorbHealth);
                    dmgRate = scale ? scaleDamage(magnitude, spellCaster, target) : magnitude;
                }
                else if (effect.mEffectId == ESM::MagicEffect::SunDamage)
                {
                    dmgRate = magnitude * sunDamageScale;
                }
                if (dmgRate <= 0.f)
                    continue;

                hasDamage = true;
                if (effect.mEffectId == ESM::MagicEffect::FireDamage
                    || effect.mEffectId == ESM::MagicEffect::ShockDamage)
                    hasExplosiveElement = true;
                if (effect.mEffectId != ESM::MagicEffect::Poison)
                    hasNonPoisonDamage = true;

                rates.push_back({ -dmgRate, end, effect.mEffectId, spell.getCaster() });
                if (end < windowSeconds)
                    times.push_back(end);
            }
        }

        if (!hasDamage)
            return result;

        std::sort(times.begin(), times.end());
        times.erase(std::unique(times.begin(), times.end(), [](float a, float b) { return std::abs(a - b) < 1e-4f; }),
            times.end());

        float hp = healthBefore;
        float deathTime = -1.f;
        for (std::size_t i = 0; i + 1 < times.size(); ++i)
        {
            const float t0 = times[i];
            const float t1 = times[i + 1];
            const float dt = t1 - t0;
            if (dt <= 0.f)
                continue;

            // Apply any DrainHealth expirations occurring at t0 before advancing through (t0, t1).
            for (const StepEntry& step : steps)
            {
                if (std::abs(step.mTime - t0) < 1e-4f)
                    hp = std::min(maxHealth, hp + step.mDelta);
            }

            const float mid = 0.5f * (t0 + t1);
            float netRate = 0.f;
            for (const RateEntry& entry : rates)
            {
                if (mid < entry.mEnd)
                    netRate += entry.mRate;
            }
            // OpenMW kills actors as soon as current health drops below 1.0.
            if (netRate < 0.f && hp + netRate * dt < 1.f)
            {
                deathTime = t0 + std::max(0.f, (hp - 1.f) / (-netRate));
                break;
            }
            hp = std::min(maxHealth, hp + netRate * dt);
        }

        if (deathTime < 0.f)
            return result;

        // Compressing a later death must not turn an already-expired Soultrap
        // into a successful trap merely because the visible death happens now.
        for (const auto& spell : stats.getActiveSpells())
            if (spell.hasFlag(ESM::ActiveSpells::Flag_Temporary))
                for (const auto& effect : spell.getEffects())
                    if (effect.mEffectId == ESM::MagicEffect::Soultrap
                        && !(effect.mFlags & ESM::ActiveEffect::Flag_Invalid) && effect.mMagnitude > 0.f
                        && effect.mTimeLeft > 0.f && effect.mTimeLeft <= deathTime)
                        return result;

        // Credit AbsorbHealth casters for the compressed damage up to deathTime.
        for (const RateEntry& entry : rates)
        {
            if (entry.mEffectId != ESM::MagicEffect::AbsorbHealth || !entry.mCaster.isSet())
                continue;
            const float activeDt = std::min(entry.mEnd, deathTime);
            const float heal = (-entry.mRate) * activeDt;
            if (heal <= 0.f)
                continue;
            const MWWorld::Ptr caster = MWBase::Environment::get().getWorldModel()->getPtr(entry.mCaster);
            if (!caster.isEmpty() && caster.getClass().isActor()
                && !caster.getClass().getCreatureStats(caster).isDead())
            {
                auto& casterStats = caster.getClass().getCreatureStats(caster);
                auto casterHealth = casterStats.getHealth();
                casterHealth.setCurrent(casterHealth.getCurrent() + heal);
                casterStats.setHealth(casterHealth);
            }
        }

        auto health = stats.getHealth();
        health.setCurrent(0.f);
        stats.setHealth(health);

        attributeLethalMagicKill(target, fallbackAttacker);

        result.mKilled = true;
        result.mDamageDealt = healthBefore;
        result.mExplosiveElement = hasExplosiveElement;
        result.mPoisonOnly = !hasNonPoisonDamage;
        return result;
    }

    bool isChargedMeleeAttackLethal(const MWWorld::Ptr& attacker, const MWWorld::Ptr& victim,
        const MWWorld::Ptr& weapon, int attackType, float magicWindowSeconds)
    {
        if (attacker.isEmpty() || victim.isEmpty() || weapon.isEmpty() || !victim.getClass().isActor()
            || weapon.getType() != ESM::Weapon::sRecordId)
            return false;

        const auto& victimStats = victim.getClass().getCreatureStats(victim);
        const float currentHealth = victimStats.getHealth().getCurrent();
        if (victimStats.isDead() || currentHealth <= 0.f)
            return false;

        MWBase::World* world = MWBase::Environment::get().getWorld();
        if (victim == getPlayer() && world->getGodModeState())
            return false;

        const float maxHealth = std::max(currentHealth, victimStats.getHealth().getModified());
        const auto& settings = Settings::game();
        const auto& gmst = world->getStore().get<ESM::GameSetting>();

        // 1. Predict physical damage of the full-strength charged melee attack.
        const auto& weaponData = weapon.get<ESM::Weapon>()->mBase->mData;
        const unsigned char* attackRange = nullptr;
        if (attackType == ESM::Weapon::AT_Chop)
            attackRange = weaponData.mChop.data();
        else if (attackType == ESM::Weapon::AT_Slash)
            attackRange = weaponData.mSlash.data();
        else if (attackType == ESM::Weapon::AT_Thrust)
            attackRange = weaponData.mThrust.data();

        float physicalDamage = attackRange ? static_cast<float>(attackRange[1]) : 0.f;
        adjustWeaponDamage(physicalDamage, weapon, attacker);
        if (isNormalWeapon(weapon))
        {
            const MagicEffects& effects = victimStats.getMagicEffects();
            const float resistance = effects.getOrDefault(ESM::MagicEffect::ResistNormalWeapons).getMagnitude() / 100.f;
            const float weakness = effects.getOrDefault(ESM::MagicEffect::WeaknessToNormalWeapons).getMagnitude() / 100.f;
            physicalDamage *= 1.f - std::min(1.f, resistance - weakness);
        }
        applyWerewolfDamageMult(victim, weapon, physicalDamage);
        if (isBrutalMeleeExhausted(attacker))
            physicalDamage *= BrutalStamina::ExhaustedDamageMultiplier;
        if (victimStats.getKnockedDown())
            physicalDamage *= gmst.find("fCombatKODamageMult")->mValue.getFloat();
        physicalDamage = std::max(0.f, physicalDamage);

        // Mirror Lua omw/combat/local.lua armor and difficulty adjustments plus Brutal skill scaling.
        if (physicalDamage > 0.f)
        {
            const float armor = std::max(0.f, victim.getClass().getArmorRating(victim, false));
            const float minMult = gmst.find("fCombatArmorMinMult")->mValue.getFloat();
            const float armorMult = std::max(physicalDamage / (physicalDamage + armor), minMult);
            physicalDamage = std::max(physicalDamage * armorMult, 1.f);
            physicalDamage = scaleDamage(physicalDamage, attacker, victim);

            if (settings.mBrutalEnabled && settings.mMeleeContactAlwaysHits && attacker == getPlayer())
            {
                const ESM::RefId skillId = weapon.getClass().getEquipmentSkill(weapon);
                if (!skillId.empty())
                {
                    const float skill = std::clamp(attacker.getClass().getSkill(attacker, skillId), 0.f, 100.f);
                    float skillMult = 1.f;
                    if (skill <= 50.f)
                    {
                        const float t = skill / 50.f;
                        skillMult = 0.30f + 0.30f * t + 0.40f * t * t;
                    }
                    else
                    {
                        const float t = (skill - 50.f) / 50.f;
                        skillMult = 1.f + 0.20f * (2.f * t - t * t);
                    }
                    physicalDamage *= skillMult;
                }
            }
        }

        // OpenMW kills actors as soon as current health drops below 1.0.
        float hpAtZero = currentHealth - physicalDamage;
        if (hpAtZero < 1.f)
            return true;

        if (magicWindowSeconds <= 0.f)
            return false;

        // 2. Include on-strike weapon enchantment damage (instant + conservative DoT within magicWindowSeconds)
        //    alongside active health effects on the victim, mirroring compressLethalMagicDamage.
        const bool inExterior = victim.isInCell()
            && (victim.getCell()->isExterior() || victim.getCell()->isQuasiExterior());
        float sunDamageScale = 0.f;
        if (inExterior)
        {
            const float sunRisen = world->getSunPercentage();
            static const float fMagicSunBlockedMult
                = world->getStore().get<ESM::GameSetting>().find("fMagicSunBlockedMult")->mValue.getFloat();
            sunDamageScale = std::clamp(
                std::max(world->getSunVisibility() * sunRisen, fMagicSunBlockedMult * sunRisen), 0.f, 1.f);
        }

        const ESM::Enchantment* enchantment = nullptr;
        const ESM::RefId enchantmentId = weapon.getClass().getEnchantment(weapon);
        if (!enchantmentId.empty())
        {
            if (const ESM::Enchantment* candidate
                = world->getStore().get<ESM::Enchantment>().search(enchantmentId))
            {
                if (candidate->mData.mType == ESM::Enchantment::WhenStrikes)
                {
                    const bool godmode = attacker == getPlayer() && world->getGodModeState();
                    float charge = weapon.getCellRef().getEnchantmentCharge();
                    if (charge == -1.f)
                        charge = static_cast<float>(getEnchantmentCharge(*candidate));
                    const int castCost = getEffectiveEnchantmentCastCost(*candidate, attacker);
                    if (godmode || charge >= static_cast<float>(castCost))
                        enchantment = candidate;
                }
            }
        }

        struct RateEntry
        {
            float mRate = 0.f; // HP/s (negative = damage, positive = restore)
            float mEnd = 0.f; // seconds remaining clamped to magicWindowSeconds
        };
        struct StepEntry
        {
            float mTime = 0.f;
            float mDelta = 0.f; // discrete HP restore on DrainHealth expiry
        };

        std::vector<RateEntry> rates;
        std::vector<StepEntry> steps;
        std::vector<float> times{ 0.f, magicWindowSeconds };
        bool hasDamage = false;

        if (enchantment)
        {
            const auto& mgefStore = world->getStore().get<ESM::MagicEffect>();
            const MagicEffects& victimEffects = victimStats.getMagicEffects();
            const bool victimHasReflect = victimEffects.getOrDefault(ESM::MagicEffect::Reflect).getMagnitude() > 0.f;
            const bool victimHasAbsorb
                = victimEffects.getOrDefault(ESM::MagicEffect::SpellAbsorption).getMagnitude() > 0.f;
            const float willpower = victimStats.getAttribute(ESM::Attribute::Willpower).getModified();
            const float luck = victimStats.getAttribute(ESM::Attribute::Luck).getModified();
            const float resistRollCap = (willpower + 0.1f * luck) * victimStats.getFatigueTerm() * 0.5f;

            auto conservativeMultiplier = [&](ESM::RefId effectId, const ESM::MagicEffect* magicEffect) -> float {
                if (!magicEffect)
                    return 0.f;
                if (victimHasAbsorb)
                    return 0.f;
                if (victimHasReflect && !(magicEffect->mData.mFlags & ESM::MagicEffect::Unreflectable))
                    return 0.f;
                if (ESM::MagicEffect::getResistanceEffect(effectId).empty())
                    return 1.f;
                const float baseResist = getEffectResistanceAttribute(effectId, &victimEffects);
                const float worstExtraResist = resistRollCap > 0.f ? 1.f : 0.f;
                const float maxResist = std::min(baseResist + worstExtraResist, 100.f);
                return std::max(0.f, 1.f - maxResist / 100.f);
            };

            for (const ESM::IndexedENAMstruct& enam : enchantment->mEffects.mList)
            {
                if (enam.mData.mRange != ESM::RT_Touch && enam.mData.mRange != ESM::RT_Target)
                    continue;
                const ESM::MagicEffect* magicEffect = mgefStore.search(enam.mData.mEffectID);
                if (!magicEffect)
                    continue;

                const ESM::RefId effectId = enam.mData.mEffectID;
                const bool hasDuration = !(magicEffect->mData.mFlags & ESM::MagicEffect::NoDuration);
                const float duration = hasDuration ? static_cast<float>(enam.mData.mDuration) : 1.f;

                if (effectId == ESM::MagicEffect::FortifyHealth)
                    return false;

                if (effectId == ESM::MagicEffect::RestoreHealth)
                {
                    const float healMax = static_cast<float>(enam.mData.mMagnMax);
                    if (healMax <= 0.f)
                        continue;
                    if (duration == 0.f)
                        hpAtZero = std::min(maxHealth, hpAtZero + healMax);
                    else
                    {
                        const float end = std::min(duration, magicWindowSeconds);
                        rates.push_back({ healMax, end });
                        if (end < magicWindowSeconds)
                            times.push_back(end);
                    }
                    continue;
                }

                if (!isHealthDamageMagicEffect(effectId))
                    continue;

                const float resistMult = conservativeMultiplier(effectId, magicEffect);
                if (resistMult <= 0.f)
                    continue;

                if (effectId == ESM::MagicEffect::DrainHealth)
                {
                    const float drainMin = static_cast<float>(enam.mData.mMagnMin) * resistMult;
                    if (drainMin <= 0.f)
                        continue;
                    hpAtZero -= drainMin;
                    if (duration < magicWindowSeconds)
                    {
                        steps.push_back({ duration, drainMin });
                        if (duration > 0.f)
                            times.push_back(duration);
                    }
                    continue;
                }

                float dmg = static_cast<float>(enam.mData.mMagnMin) * resistMult;
                if (effectId == ESM::MagicEffect::SunDamage)
                    dmg *= sunDamageScale;
                else if (settings.mBrutalEnabled && attacker != victim)
                    dmg = scaleDamage(dmg, attacker, victim);
                if (dmg <= 0.f)
                    continue;

                if (duration == 0.f)
                {
                    hpAtZero -= dmg;
                }
                else
                {
                    const float end = std::min(duration, magicWindowSeconds);
                    hasDamage = true;
                    rates.push_back({ -dmg, end });
                    if (end < magicWindowSeconds)
                        times.push_back(end);
                }
            }
        }

        // Physical damage plus instant on-strike effects (including Drain Health) kill at t = 0.
        if (hpAtZero < 1.f)
            return true;

        // Avoid compressing future DoT ticks on actors whose script guards health thresholds.
        const ESM::RefId& script = victim.getClass().getScript(victim);
        if (!script.empty()
            && MWBase::Environment::get().getScriptManager()->protectsHealthThresholds(
                script, victim.getCellRef().getRefId()))
            return false;

        const ESM::RefId weaponRefId = weapon.getCellRef().getRefId();
        const ESM::RefNum attackerRefNum = attacker.getCellRef().getRefNum();
        const ESM::RefNum weaponRefNum = weapon.getCellRef().getRefNum();

        for (const ActiveSpells::ActiveSpellParams& spell : victimStats.getActiveSpells())
        {
            // A fresh non-stackable strike from the same weapon refreshes its own active enchantment.
            if (enchantment && !spell.hasFlag(ESM::ActiveSpells::Flag_Stackable)
                && spell.getSourceSpellId() == weaponRefId && spell.getCaster() == attackerRefNum
                && spell.getItem() == weaponRefNum)
                continue;

            const bool isTemporary = spell.hasFlag(ESM::ActiveSpells::Flag_Temporary);
            const MWWorld::Ptr spellCaster = spell.getCaster().isSet()
                ? MWBase::Environment::get().getWorldModel()->getPtr(spell.getCaster())
                : MWWorld::Ptr();

            for (const ESM::ActiveEffect& effect : spell.getEffects())
            {
                if (effect.mFlags & ESM::ActiveEffect::Flag_Invalid)
                    continue;
                if (effect.mEffectId == ESM::MagicEffect::FortifyHealth && isTemporary
                    && (effect.mFlags & ESM::ActiveEffect::Flag_Applied) && effect.mMagnitude > 0.f
                    && effect.mTimeLeft > 0.f && effect.mTimeLeft < magicWindowSeconds)
                    return false;
                if (effect.mEffectId == ESM::MagicEffect::DrainHealth)
                {
                    if (isTemporary && (effect.mFlags & ESM::ActiveEffect::Flag_Applied)
                        && effect.mTimeLeft > 0.f && effect.mTimeLeft < magicWindowSeconds && effect.mMagnitude > 0.f)
                    {
                        steps.push_back({ effect.mTimeLeft, effect.mMagnitude });
                        times.push_back(effect.mTimeLeft);
                    }
                    continue;
                }
                if (isTemporary && (effect.mDuration == 0.f || effect.mTimeLeft <= 0.f))
                    continue;

                const float end = isTemporary ? std::min(effect.mTimeLeft, magicWindowSeconds) : magicWindowSeconds;
                if (end <= 0.f)
                    continue;

                const float magnitude = effect.mEffectId == ESM::MagicEffect::RestoreHealth
                    ? effect.mMaxMagnitude : effect.mMinMagnitude;
                if (magnitude <= 0.f)
                    continue;

                if (effect.mEffectId == ESM::MagicEffect::RestoreHealth)
                {
                    rates.push_back({ magnitude, end });
                    if (end < magicWindowSeconds)
                        times.push_back(end);
                    continue;
                }

                float dmgRate = 0.f;
                if (effect.mEffectId == ESM::MagicEffect::FireDamage
                    || effect.mEffectId == ESM::MagicEffect::ShockDamage
                    || effect.mEffectId == ESM::MagicEffect::FrostDamage
                    || effect.mEffectId == ESM::MagicEffect::DamageHealth
                    || effect.mEffectId == ESM::MagicEffect::Poison
                    || effect.mEffectId == ESM::MagicEffect::AbsorbHealth)
                {
                    dmgRate = magnitude;
                    if (settings.mBrutalEnabled && !spellCaster.isEmpty() && spellCaster != victim
                        && spellCaster.getClass().isActor())
                        dmgRate = scaleDamage(dmgRate, spellCaster, victim);
                }
                else if (effect.mEffectId == ESM::MagicEffect::SunDamage)
                {
                    dmgRate = magnitude * sunDamageScale;
                }
                if (dmgRate <= 0.f)
                    continue;

                hasDamage = true;
                rates.push_back({ -dmgRate, end });
                if (end < magicWindowSeconds)
                    times.push_back(end);
            }
        }

        if (!hasDamage)
            return false;

        std::sort(times.begin(), times.end());
        times.erase(std::unique(times.begin(), times.end(), [](float a, float b) { return std::abs(a - b) < 1e-4f; }),
            times.end());

        float hp = hpAtZero;
        for (std::size_t i = 0; i + 1 < times.size(); ++i)
        {
            const float t0 = times[i];
            const float t1 = times[i + 1];
            const float dt = t1 - t0;
            if (dt <= 0.f)
                continue;

            for (const StepEntry& step : steps)
            {
                if (std::abs(step.mTime - t0) < 1e-4f)
                    hp = std::min(maxHealth, hp + step.mDelta);
            }

            const float mid = 0.5f * (t0 + t1);
            float netRate = 0.f;
            for (const RateEntry& entry : rates)
            {
                if (mid < entry.mEnd)
                    netRate += entry.mRate;
            }
            if (netRate < 0.f && hp + netRate * dt < 1.f)
                return true;
            hp = std::min(maxHealth, hp + netRate * dt);
        }
        return false;
    }

    void startMagicLethalRagdoll(const MWWorld::Ptr& target, const osg::Vec3f& velocity, const osg::Vec3f& hitPoint)
    {
        if (!Settings::game().mBrutalRagdoll || target.isEmpty() || target == getPlayer() || !target.isInCell()
            || !target.getClass().isActor() || !target.getClass().getCreatureStats(target).isDead())
            return;
        if (target.getType() != ESM::REC_NPC_ && !MWPhysics::findCreatureRig(target))
            return;
        try
        {
            auto world = MWBase::Environment::get().getWorld();
            world->startNpcRagdoll(target, velocity, hitPoint);
        }
        catch (const std::exception& error)
        {
            Log(Debug::Warning) << "Immediate lethal magic ragdoll unavailable: " << error.what();
        }
    }

    bool applyOnStrikeEnchantment(const MWWorld::Ptr& attacker, const MWWorld::Ptr& victim, const MWWorld::Ptr& object,
        const osg::Vec3f& hitPosition, const bool fromProjectile, const bool deferLethalForHitAction)
    {
        const ESM::RefId enchantmentName = !object.isEmpty() ? object.getClass().getEnchantment(object) : ESM::RefId();
        if (!enchantmentName.empty())
        {
            const ESM::Enchantment* enchantment
                = MWBase::Environment::get().getESMStore()->get<ESM::Enchantment>().find(enchantmentName);
            if (enchantment->mData.mType == ESM::Enchantment::WhenStrikes)
            {
                const bool aliveBefore = !victim.isEmpty() && victim.getClass().isActor()
                    && !victim.getClass().getCreatureStats(victim).isDead();
                MWMechanics::CastSpell cast(attacker, victim, fromProjectile);
                cast.mHitPosition = hitPosition;
                cast.mDeferLethalToWeaponHit = deferLethalForHitAction;
                cast.cast(object, false);
                // Apply magic effects directly instead of waiting a frame to allow soul trap to work on one-hit kills
                if (!victim.isEmpty() && victim.getClass().isActor())
                {
                    const bool defer = deferLethalForHitAction && canCompressLethalMagic(victim);
                    struct DeferGuard
                    {
                        CreatureStats* mStats = nullptr;
                        ~DeferGuard()
                        {
                            if (mStats)
                                mStats->mBrutalDeferOnStrikeLethal = false;
                        }
                    } guard;
                    if (defer)
                    {
                        auto& victimStats = victim.getClass().getCreatureStats(victim);
                        victimStats.mBrutalDeferOnStrikeLethal = true;
                        if (!victimStats.mBrutalDeferredOnStrikeKill)
                            victimStats.mBrutalDeferredOnStrikeAttacker = MWWorld::SafePtr(attacker);
                        guard.mStats = &victimStats;
                    }
                    MWBase::Environment::get().getMechanicsManager()->updateMagicEffects(victim);
                    if (deferLethalForHitAction && !defer && aliveBefore
                        && victim.getClass().getCreatureStats(victim).isDead())
                    {
                        // Non-compressed targets retain native damage ticks,
                        // including real instant deaths. weaponPrimary suppressed
                        // the spell launch, and a later HitAction sees a dead
                        // victim, so attach its weapon-sized impulse here once.
                        osg::Vec3f forward(0.f, 1.f, 0.f);
                        if (!attacker.isEmpty())
                        {
                            const osg::Vec3f delta = victim.getRefData().getPosition().asVec3()
                                - attacker.getRefData().getPosition().asVec3();
                            forward.set(delta.x(), delta.y(), 0.f);
                            if (forward.normalize() < 1e-3f)
                                forward.set(0.f, 1.f, 0.f);
                        }
                        startMagicLethalRagdoll(victim,
                            forward * 180.f + osg::Vec3f(0.f, 0.f, 60.f), hitPosition);
                    }
                }
                return true;
            }
        }
        return false;
    }

    namespace
    {
        // The player's held guard protects a frontal arc. The first-person guard is a
        // viewmodel in front of the camera, not a surface on the body's arm, so AI
        // contact rays met it only by chance.
        bool isInFrontalGuard(const MWWorld::Ptr& blocker, osg::Vec3f towardSource)
        {
            constexpr float frontalArcDegrees = 70.f;
            const osg::Vec3f forward = osg::Quat(blocker.getRefData().getPosition().rot[2], osg::Vec3f(0, 0, -1))
                * osg::Vec3f(0, 1, 0);
            towardSource.z() = 0.f;
            return towardSource.normalize() >= 1e-3f
                && towardSource * forward >= std::cos(osg::DegreesToRadians(frontalArcDegrees));
        }

        bool isInFrontalGuard(const MWWorld::Ptr& attacker, const MWWorld::Ptr& blocker)
        {
            return isInFrontalGuard(blocker,
                attacker.getRefData().getPosition().asVec3() - blocker.getRefData().getPosition().asVec3());
        }

        bool hasAdaptiveGuardMesh(const MWWorld::Ptr& target)
        {
            if (target.isEmpty() || target == getPlayer() || !target.getClass().isNpc()
                || !Settings::game().mDarkMessiahNpcCombat)
                return false;
            const auto& stats = target.getClass().getCreatureStats(target);
            if (stats.isDead() || (!(stats.mBrutalNpcGuardRequested && stats.mBrutalBlockRaised)
                    && !stats.mBrutalBlockAttackBracing))
                return false;
            const auto* npc = dynamic_cast<const MWRender::NpcAnimation*>(
                MWBase::Environment::get().getWorld()->getAnimation(target));
            return npc && npc->hasNpcGuardMeshForCombat();
        }

        bool isAdaptiveGuardSurface(const MWWorld::Ptr& target, int part)
        {
            if (!hasAdaptiveGuardMesh(target))
                return false;
            return part == (target.getClass().getCreatureStats(target).mBrutalParry
                    ? ESM::PRT_Weapon : ESM::PRT_Shield);
        }

        void logNpcGuardContact(const MWWorld::Ptr& blocker, const osg::Vec3f& origin, const osg::Vec3f& end,
            const std::optional<MWRender::NpcAnimation::NpcGuardMeshTrace>& contact)
        {
            static const bool enabled = [] {
                const char* flag = std::getenv("BRUTAL_GUARD_CONTACT_AUDIT");
                return flag && std::string_view(flag) == "1";
            }();
            if (!enabled)
                return;
            std::ostringstream data;
            data << std::setprecision(17) << "{\"time\":"
                 << MWBase::Environment::get().getWorld()->getTimeManager()->getSimulationTime()
                 << ",\"valid\":" << (contact ? "true" : "false");
            const auto vector = [&](const char* name, const osg::Vec3f& value) {
                data << ",\"" << name << "\":[" << value.x() << ',' << value.y() << ',' << value.z() << ']';
            };
            vector("origin", origin);
            vector("end", end);
            if (contact)
            {
                data << ",\"frame\":" << contact->frame << ",\"gap\":";
                if (std::isfinite(contact->gap))
                    data << contact->gap;
                else
                    data << "null";
                data << ",\"hit\":" << (contact->hit ? "true" : "false");
                vector("point", contact->point);
            }
            if (const auto* base = blocker.getRefData().getBaseNode())
            {
                const auto worlds = base->getWorldMatrices();
                if (!worlds.empty())
                {
                    data << ",\"actorWorld\":[";
                    for (unsigned i = 0; i < 16; ++i)
                        data << (i ? "," : "") << worlds.front().ptr()[i];
                    data << ']';
                }
            }
            data << '}';
            Log(Debug::Info) << "BRUTAL_GUARD_CONTACT " << data.str();
        }

        void openBrutalGuard(const MWWorld::Ptr& blocker)
        {
            auto& stats = blocker.getClass().getCreatureStats(blocker);
            const double now = MWBase::Environment::get().getWorld()->getTimeManager()->getSimulationTime();
            const bool npcBlocker = blocker != getPlayer() && blocker.getClass().isNpc();
            const double brokenDuration = npcBlocker ? 1.2 : 1.0;
            stats.mBrutalNpcGuardRequested = false;
            stats.mBrutalGuardUntil = 0.0;
            stats.mBrutalGuardBrokenUntil = std::max(stats.mBrutalGuardBrokenUntil, now + brokenDuration);
            stats.mBrutalGuardCooldownUntil = std::max(stats.mBrutalGuardCooldownUntil, now + brokenDuration);
            stats.mBrutalFastPressure = 0;
            stats.mBrutalParryResult = BrutalParry_Broken;
            if (npcBlocker)
            {
                stats.mBrutalGuardBreakRecoil = true;
                BrutalStamina::delayNpcRecovery(stats.mBrutalStamina, now, BrutalStamina::NpcGuardBreakRecoveryDelay);
            }
        }

        constexpr float heavyBlockStaminaFraction = 2.f / 9.f;

        float blockStaminaCost(const DynamicStat<float>& fatigue, float fraction)
        {
            return std::max(0.f, fatigue.getBase()) * fraction;
        }

        bool brutalCombatStaminaEnabled()
        {
            const auto& game = Settings::game();
            return game.mBrutalStamina && game.mBrutalStaminaCombat;
        }

        float defenderBlockStaminaCost(
            const MWWorld::Ptr& blocker, float fraction, bool melee = true, bool heavy = false)
        {
            const auto& game = Settings::game();
            const bool npcBlocker = blocker != getPlayer() && blocker.getClass().isNpc();
            const float blockSkill = blocker.getClass().getSkill(blocker, ESM::Skill::Block);
            if (game.mBrutalEnabled && brutalCombatStaminaEnabled() && melee && heavy && npcBlocker)
            {
                return blockStaminaCost(
                           blocker.getClass().getCreatureStats(blocker).getFatigue(),
                           BrutalStamina::NpcHeavyShieldBlockFraction)
                    * BrutalStamina::npcHeavyShieldBlockMultiplier(blockSkill);
            }
            float multiplier = game.mBrutalEnabled && brutalCombatStaminaEnabled()
                ? BrutalStamina::blockSkillMultiplier(blockSkill)
                : 1.f;
            if (game.mBrutalEnabled && melee && npcBlocker)
                multiplier *= .85f;
            return blockStaminaCost(blocker.getClass().getCreatureStats(blocker).getFatigue(), fraction) * multiplier;
        }

        bool canAbsorbChargedAttack(const MWWorld::Ptr& blocker)
        {
            if (!brutalCombatStaminaEnabled() || MWBase::Environment::get().getWorld()->getGodModeState())
                return true;
            return blocker.getClass().getCreatureStats(blocker).getFatigue().getCurrent()
                >= defenderBlockStaminaCost(blocker, heavyBlockStaminaFraction);
        }

        bool canAbsorbNpcChargedShield(const MWWorld::Ptr& blocker)
        {
            if (!brutalCombatStaminaEnabled())
                return false;
            return blocker.getClass().getCreatureStats(blocker).getFatigue().getCurrent()
                >= defenderBlockStaminaCost(blocker, BrutalStamina::NpcHeavyShieldBlockFraction, true, true);
        }

        // Count guard contacts with either set of fatigue rules.
        void recordBrutalGuardBlock(const MWWorld::Ptr& attacker, const MWWorld::Ptr& blocker)
        {
            ++blocker.getClass().getCreatureStats(blocker).mBrutalGuardBlocks;
            if (attacker.getClass().isNpc() && attacker != getPlayer())
            {
                const double now = MWBase::Environment::get().getWorld()->getTimeManager()->getSimulationTime();
                auto& stats = attacker.getClass().getCreatureStats(attacker);
                stats.mBrutalBlockedByTarget = now - stats.mBrutalLastBlockedByTargetAt <= 10.0
                    ? std::min(10, stats.mBrutalBlockedByTarget + 1) : 1;
                stats.mBrutalLastBlockedByTargetAt = now;
            }
        }

        // Impacts against a guard cost more to deliver than to absorb. Fractions of
        // maximum match the player's nine-unit stamina scale and do not favour a
        // particular race/level. Ordinary open hits and misses keep their old costs.
        void spendBrutalBlockStamina(
            const MWWorld::Ptr& attacker, const MWWorld::Ptr& blocker, bool heavy, bool timedParry = false,
            bool activeGuard = true)
        {
            recordBrutalGuardBlock(attacker, blocker);
            if (!brutalCombatStaminaEnabled())
                return;
            const auto spend = [](const MWWorld::Ptr& actor, float amount) {
                if (actor == getPlayer() && MWBase::Environment::get().getWorld()->getGodModeState())
                    return;
                auto& stats = actor.getClass().getCreatureStats(actor);
                auto fatigue = stats.getFatigue();
                fatigue.setCurrent(std::max(0.f, fatigue.getCurrent() - amount));
                stats.setFatigue(fatigue);
            };
            auto& attackerStats = attacker.getClass().getCreatureStats(attacker);
            auto& stamina = attackerStats.mBrutalStamina;
            const bool player = attacker == getPlayer();
            const bool progressive = player && Settings::game().mBrutalEnabled;
            const bool godmode = player && MWBase::Environment::get().getWorld()->getGodModeState();
            // A staff/spear sweep can meet several guards in one stroke. Its
            // attacker pays once, while each contacted guard pays its own cost.
            const bool npcBlocker = blocker != getPlayer() && blocker.getClass().isNpc();
            if (!progressive || !stamina.mGuardCostPaid)
            {
                float fraction = heavy ? 3.f / 9.f : 2.f / 9.f;
                if (heavy && progressive && activeGuard && npcBlocker)
                    fraction = BrutalStamina::PlayerHeavyBlockedFraction;
                else if (progressive && activeGuard && !heavy && !godmode)
                    fraction = BrutalStamina::blockedFastFraction(stamina,
                        MWBase::Environment::get().getWorld()->getTimeManager()->getSimulationTime());
                const float guardCost = blockStaminaCost(attackerStats.getFatigue(), fraction);
                // The hit key already paid for this swing, even on a miss.
                // A guard replaces that fee; its existing price is the total.
                spend(attacker, progressive ? BrutalStamina::guardTopUp(stamina, guardCost) : guardCost);
                if (progressive)
                {
                    stamina.mGuardCostPaid = true;
                    if (!godmode && attackerStats.getFatigue().getCurrent() <= 0.f)
                        stamina.mExhausted = true;
                }
            }
            if (!timedParry && !isBrutalWeakMeleeStrike(attacker))
            {
                const float blockerFraction = heavy
                    ? (npcBlocker ? BrutalStamina::NpcHeavyShieldBlockFraction : heavyBlockStaminaFraction)
                    : (npcBlocker ? BrutalStamina::NpcLightBlockFraction : 1.f / 9.f);
                spend(blocker, defenderBlockStaminaCost(blocker, blockerFraction, true, heavy));
                auto& blockerStats = blocker.getClass().getCreatureStats(blocker);
                if (npcBlocker)
                {
                    const double now = MWBase::Environment::get().getWorld()->getTimeManager()->getSimulationTime();
                    BrutalStamina::delayNpcRecovery(
                        blockerStats.mBrutalStamina, now, BrutalStamina::NpcBlockHitRecoveryDelay);
                    if (heavy)
                        blockerStats.mBrutalLastHeavyGuardHitAt = now;
                }
                if (blockerStats.getFatigue().getCurrent() <= 0.f)
                    openBrutalGuard(blocker);
            }
        }

        bool brutalGuardBreakingAttack(const MWWorld::Ptr& attacker, float strength)
        {
            if (isBrutalWeakMeleeStrike(attacker))
                return false;
            const auto& stats = attacker.getClass().getCreatureStats(attacker);
            return attacker == getPlayer() ? !stats.mBrutalFastStrike && strength >= .8f
                                          : stats.mBrutalGuardBreakingAttack;
        }

        bool hasNpcGuardImpact(const MWWorld::Ptr& attacker, const MWWorld::Ptr& blocker,
            const osg::Vec3f& hitPosition, int contactPart)
        {
            // A vanilla blood position alone cannot authenticate a guard contact.
            if (!Settings::game().mBrutalMeleeGeometry && !isAdaptiveGuardSurface(blocker, contactPart))
                return false;
            const auto* animation = dynamic_cast<const MWRender::NpcAnimation*>(
                MWBase::Environment::get().getWorld()->getAnimation(blocker));
            if (!animation)
                return false;
            const auto origin = getMeleeAim(attacker).first;
            const auto contact = animation->traceNpcGuardMeshForCombat(origin, hitPosition);
            logNpcGuardContact(blocker, origin, hitPosition, contact);
            return contact && std::isfinite(contact->gap) && contact->gap <= sNpcGuardContactMargin;
        }

        // A parried blow wears the weapon as much as a blocked one wears a shield.
        void wearParryingWeapon(float damage, const MWWorld::Ptr& weapon, const MWWorld::Ptr& holder)
        {
            if (!Warband::enabled())
            {
                MWWorld::Ptr item = weapon;
                MWMechanics::reduceWeaponCondition(damage, true, item, holder);
                return;
            }
            int health = weapon.getClass().getItemHealth(weapon);
            health -= std::min(health, std::max(1, static_cast<int>(damage)));
            weapon.getCellRef().setCharge(health);
            if (health == 0)
                holder.getClass().getInventoryStore(holder).unequipItem(weapon);
        }

        bool parryMeleeAttack(
            const MWWorld::Ptr& attacker, const MWWorld::Ptr& blocker, float damage, bool anySide)
        {
            MWMechanics::CreatureStats& stats = blocker.getClass().getCreatureStats(blocker);
            if (!anySide && !isInFrontalGuard(attacker, blocker))
            {
                stats.mBrutalParryResult = BrutalParry_Broken;
                return false; // The blow comes from outside the guard and lands.
            }
            const double now = MWBase::Environment::get().getWorld()->getTimeManager()->getSimulationTime();
            const float parryWindow = Settings::game().mDarkMessiahParryWindow.get();
            const double guardAge = now - stats.mBrutalBlockRaisedAt;
            const bool timed = guardAge <= parryWindow;
            constexpr float clinchWindowFraction = .7f;

            MWWorld::InventoryStore& inv = blocker.getClass().getInventoryStore(blocker);
            const auto parrying = inv.getSlot(MWWorld::InventoryStore::Slot_CarriedRight);
            if (parrying != inv.end())
            {
                MWWorld::Ptr parryWeapon = *parrying;
                wearParryingWeapon(damage, parryWeapon, blocker);
            }
            const auto sounds = MWBase::Environment::get().getSoundManager();
            // Every deflection has a contact impact. The versus grind belongs to
            // a clinch that actually starts, rather than the wider timed-parry window.
            if (!playWarbandSound(blocker, "clash")
                && !sounds->playSound3D(blocker, ESM::RefId::stringRefId("Brutal Sword Contact"), 1.f, 1.f))
                sounds->playSound3D(blocker, ESM::RefId::stringRefId("Heavy Armor Hit"), 1.f, 1.f);
            // Warband has its own parried reaction instead of the stagger.
            if (timed && !Warband::enabled() && attacker.getClass().isNpc()
                && (guardAge > parryWindow * clinchWindowFraction
                    || !MWBase::Environment::get().getMechanicsManager()->requestSwordClinch(blocker, attacker)))
                attacker.getClass().getCreatureStats(attacker).mBrutalParried = true;
            stats.mBrutalParryResult = timed ? BrutalParry_Timed : BrutalParry_Parried;
            spendBrutalBlockStamina(attacker, blocker,
                attacker.getClass().getCreatureStats(attacker).mBrutalGuardBreakingAttack, timed);
            if (blocker == getPlayer())
                blocker.getClass().skillUsageSucceeded(blocker, ESM::Skill::Block, ESM::Skill::Block_Success);
            return true;
        }
    }

    bool blockVanillaMeleeAttack(const MWWorld::Ptr& attacker, const MWWorld::Ptr& blocker, const MWWorld::Ptr& weapon,
        float damage, float attackStrength)
    {
        if (!blocker.getClass().hasInventoryStore(blocker))
            return false;

        MWMechanics::CreatureStats& blockerStats = blocker.getClass().getCreatureStats(blocker);

        if (blockerStats.getKnockedDown() // Used for both knockout or knockdown
            || blockerStats.getHitRecovery() || blockerStats.isParalyzed())
            return false;

        if (!MWBase::Environment::get().getMechanicsManager()->isReadyToBlock(blocker))
            return false;

        MWWorld::InventoryStore& inv = blocker.getClass().getInventoryStore(blocker);
        MWWorld::ContainerStoreIterator shield = inv.getSlot(MWWorld::InventoryStore::Slot_CarriedLeft);
        if (shield == inv.end() || shield->getType() != ESM::Armor::sRecordId)
            return false;

        if (!blocker.getRefData().getBaseNode())
            return false; // shouldn't happen

        float angleDegrees = osg::RadiansToDegrees(signedAngleRadians(
            (attacker.getRefData().getPosition().asVec3() - blocker.getRefData().getPosition().asVec3()),
            blocker.getRefData().getBaseNode()->getAttitude() * osg::Vec3f(0, 1, 0), osg::Vec3f(0, 0, 1)));

        const MWWorld::Store<ESM::GameSetting>& gmst
            = MWBase::Environment::get().getESMStore()->get<ESM::GameSetting>();
        static const float fCombatBlockLeftAngle = gmst.find("fCombatBlockLeftAngle")->mValue.getFloat();
        if (angleDegrees < fCombatBlockLeftAngle)
            return false;
        static const float fCombatBlockRightAngle = gmst.find("fCombatBlockRightAngle")->mValue.getFloat();
        if (angleDegrees > fCombatBlockRightAngle)
            return false;

        MWMechanics::CreatureStats& attackerStats = attacker.getClass().getCreatureStats(attacker);

        float blockTerm = blocker.getClass().getSkill(blocker, ESM::Skill::Block)
            + 0.2f * blockerStats.getAttribute(ESM::Attribute::Agility).getModified()
            + 0.1f * blockerStats.getAttribute(ESM::Attribute::Luck).getModified();
        float enemySwing = attackStrength;
        static const float fSwingBlockMult = gmst.find("fSwingBlockMult")->mValue.getFloat();
        static const float fSwingBlockBase = gmst.find("fSwingBlockBase")->mValue.getFloat();
        float swingTerm = enemySwing * fSwingBlockMult + fSwingBlockBase;

        float blockerTerm = blockTerm * swingTerm;
        if (blocker.getClass().getMovementSettings(blocker).mPosition[1] <= 0)
        {
            static const float fBlockStillBonus = gmst.find("fBlockStillBonus")->mValue.getFloat();
            blockerTerm *= fBlockStillBonus;
        }
        blockerTerm *= blockerStats.getFatigueTerm();

        float attackerSkill = 0;
        if (weapon.isEmpty())
            attackerSkill = attacker.getClass().getSkill(attacker, ESM::Skill::HandToHand);
        else
            attackerSkill = attacker.getClass().getSkill(attacker, weapon.getClass().getEquipmentSkill(weapon));
        float attackerTerm = attackerSkill + 0.2f * attackerStats.getAttribute(ESM::Attribute::Agility).getModified()
            + 0.1f * attackerStats.getAttribute(ESM::Attribute::Luck).getModified();
        attackerTerm *= attackerStats.getFatigueTerm();

        static const int iBlockMaxChance = gmst.find("iBlockMaxChance")->mValue.getInteger();
        static const int iBlockMinChance = gmst.find("iBlockMinChance")->mValue.getInteger();
        int x = std::clamp(static_cast<int>(blockerTerm - attackerTerm), iBlockMinChance, iBlockMaxChance);

        auto& prng = MWBase::Environment::get().getWorld()->getPrng();
        if (Misc::Rng::roll0to99(prng) < x)
        {
            MWBase::SoundManager* sndMgr = MWBase::Environment::get().getSoundManager();
            const ESM::RefId skill = shield->getClass().getEquipmentSkill(*shield);
            if (skill == ESM::Skill::LightArmor)
                sndMgr->playSound3D(blocker, ESM::RefId::stringRefId("Light Armor Hit"), 1.0f, 1.0f);
            else if (skill == ESM::Skill::MediumArmor)
                sndMgr->playSound3D(blocker, ESM::RefId::stringRefId("Medium Armor Hit"), 1.0f, 1.0f);
            else if (skill == ESM::Skill::HeavyArmor)
                sndMgr->playSound3D(blocker, ESM::RefId::stringRefId("Heavy Armor Hit"), 1.0f, 1.0f);

            // Reduce shield durability by incoming damage
            int shieldhealth = shield->getClass().getItemHealth(*shield);

            shieldhealth -= std::min(shieldhealth, int(damage));
            shield->getCellRef().setCharge(shieldhealth);
            if (shieldhealth == 0)
                inv.unequipItem(*shield);
            // Reduce blocker fatigue
            static const float fFatigueBlockBase = gmst.find("fFatigueBlockBase")->mValue.getFloat();
            static const float fFatigueBlockMult = gmst.find("fFatigueBlockMult")->mValue.getFloat();
            static const float fWeaponFatigueBlockMult = gmst.find("fWeaponFatigueBlockMult")->mValue.getFloat();
            MWMechanics::DynamicStat<float> fatigue = blockerStats.getFatigue();
            float normalizedEncumbrance = blocker.getClass().getNormalizedEncumbrance(blocker);
            normalizedEncumbrance = std::min(1.f, normalizedEncumbrance);
            float fatigueLoss = fFatigueBlockBase + normalizedEncumbrance * fFatigueBlockMult;
            if (!weapon.isEmpty())
                fatigueLoss += weapon.getClass().getWeight(weapon) * attackStrength * fWeaponFatigueBlockMult;
            if (attacker == getPlayer() && Settings::game().mBrutalEnabled && brutalCombatStaminaEnabled())
                spendBrutalBlockStamina(attacker, blocker, brutalGuardBreakingAttack(attacker, attackStrength), false, false);
            else
            {
                fatigue.setCurrent(fatigue.getCurrent() - fatigueLoss);
                blockerStats.setFatigue(fatigue);
            }

            blockerStats.setBlock(true);

            recordBrutalGuardBlock(attacker, blocker);
            if (blocker == getPlayer())
                blocker.getClass().skillUsageSucceeded(blocker, ESM::Skill::Block, ESM::Skill::Block_Success);

            return true;
        }
        return false;
    }

    bool isBrutalMeleeExhausted(const MWWorld::Ptr& actor)
    {
        if (actor != getPlayer() || !Settings::game().mBrutalEnabled || !brutalCombatStaminaEnabled()
            || MWBase::Environment::get().getWorld()->getGodModeState())
            return false;
        const auto& stats = actor.getClass().getCreatureStats(actor);
        return BrutalStamina::exhausted(stats.mBrutalStamina, stats.getFatigue().getCurrent(), stats.getFatigue().getBase());
    }

    bool isBrutalWeakMeleeStrike(const MWWorld::Ptr& actor)
    {
        return actor == getPlayer() && Settings::game().mBrutalEnabled && brutalCombatStaminaEnabled()
            && !MWBase::Environment::get().getWorld()->getGodModeState()
            && actor.getClass().getCreatureStats(actor).mBrutalStamina.mExhaustedStrike;
    }

    bool isBrutalChargedAttack(const MWWorld::Ptr& attacker, float strength)
    {
        return brutalGuardBreakingAttack(attacker, strength);
    }

    static bool resolveMeleeBlock(const MWWorld::Ptr& attacker, const MWWorld::Ptr& blocker,
        const MWWorld::Ptr& weapon, float damage, float attackStrength, const osg::Vec3f& hitPosition,
        int contactPart, bool brutalPowered);

    bool playWarbandSound(const MWWorld::Ptr& source, std::string_view folder)
    {
        if (!Warband::enabled())
            return false;
        const VFS::Manager* vfs = MWBase::Environment::get().getResourceSystem()->getVFS();
        const std::string path = "sound/warband/" + std::string(folder) + "/";
        std::vector<VFS::Path::Normalized> files;
        for (const auto& file : vfs->getRecursiveDirectoryIterator(std::string_view(path)))
            files.emplace_back(file);
        if (files.empty())
            return false;
        auto& prng = MWBase::Environment::get().getWorld()->getPrng();
        const auto& file = files[Misc::Rng::rollDice(static_cast<int>(files.size()), prng)];
        return MWBase::Environment::get().getSoundManager()->playSound3D(source, file, 1.f, 1.f) != nullptr;
    }

    bool carriesUsableShield(const MWWorld::Ptr& actor)
    {
        if (!actor.getClass().isActor() || !actor.getClass().hasInventoryStore(actor))
            return false;
        const auto& inventory = actor.getClass().getInventoryStore(actor);
        const auto left = inventory.getSlot(MWWorld::InventoryStore::Slot_CarriedLeft);
        if (left == inventory.end() || left->getType() != ESM::Armor::sRecordId)
            return false;
        const auto right = inventory.getSlot(MWWorld::InventoryStore::Slot_CarriedRight);
        return !(actor.getClass().getCreatureStats(actor).getDrawState() == DrawState::Weapon
            && right != inventory.end() && right->getType() == ESM::Weapon::sRecordId
            && Warband::occupiesBothHands(right->get<ESM::Weapon>()->mBase->mData.mType));
    }

    bool shieldFatigueLeft(const MWWorld::Ptr& actor)
    {
        if (!Warband::balancing())
            return true;
        if (actor == getPlayer() && MWBase::Environment::get().getWorld()->getGodModeState())
            return true;
        const auto& fatigue = actor.getClass().getCreatureStats(actor).getFatigue();
        return fatigue.getCurrent() >= fatigue.getModified() * Warband::shieldMinFatigue;
    }

    // A shield block costs what Warband Combat Balancing says, in place of any other block cost.
    static void drainShield(const MWWorld::Ptr& blocker, float fatigueBefore, float damage)
    {
        if (blocker == getPlayer() && MWBase::Environment::get().getWorld()->getGodModeState())
            return;
        CreatureStats& stats = blocker.getClass().getCreatureStats(blocker);
        auto fatigue = stats.getFatigue();
        fatigue.setCurrent(std::max(0.f,
            fatigueBefore - Warband::shieldDrain(damage, blocker.getClass().getSkill(blocker, ESM::Skill::Block))));
        stats.setFatigue(fatigue);
    }

    float warbandJumpCost(const MWWorld::Ptr& actor)
    {
        const CreatureStats& stats = actor.getClass().getCreatureStats(actor);
        const float encumbrance = std::clamp(actor.getClass().getNormalizedEncumbrance(actor), 0.f, 1.f);
        const auto& game = Settings::game();
        if (actor == getPlayer() && game.mBrutalEnabled && game.mBrutalStamina && game.mBrutalStaminaJump.get() == 1)
            return std::max(0.f, stats.getFatigue().getBase())
                * BrutalStamina::jumpFraction(actor.getClass().getSkill(actor, ESM::Skill::Acrobatics), encumbrance);
        if (actor == getPlayer() && game.mBrutalEnabled && game.mBrutalStamina && game.mBrutalStaminaJump.get() != 2)
            return 0.f;
        const auto& gmst = MWBase::Environment::get().getESMStore()->get<ESM::GameSetting>();
        return gmst.find("fFatigueJumpBase")->mValue.getFloat()
            + encumbrance * gmst.find("fFatigueJumpMult")->mValue.getFloat();
    }

    float warbandWindupSeconds(const MWWorld::Ptr& actor, const MWWorld::Ptr& weapon)
    {
        const CreatureStats& stats = actor.getClass().getCreatureStats(actor);
        const float full = stats.getFatigue().getModified();
        return Warband::windupSeconds(weapon.get<ESM::Weapon>()->mBase->mData.mType == ESM::Weapon::ShortBladeOneHand,
            weapon.getClass().getWeight(weapon), stats.getAttribute(ESM::Attribute::Strength).getModified(),
            full > 0.f ? std::max(0.f, stats.getFatigue().getCurrent()) / full : 1.f,
            stats.getAttribute(ESM::Attribute::Agility).getModified(),
            actor.getClass().getSkill(actor, weapon.getClass().getEquipmentSkill(weapon)));
    }

    bool isPlayerArmedForArrest(const MWWorld::Ptr& player)
    {
        if (!Settings::game().mWarbandNativeQols || player != getPlayer()
            || player.getClass().getCreatureStats(player).getDrawState() != DrawState::Weapon)
            return false;
        const auto& inventory = player.getClass().getInventoryStore(player);
        const auto right = inventory.getSlot(MWWorld::InventoryStore::Slot_CarriedRight);
        return right == inventory.end()
            || (right->getType() != ESM::Lockpick::sRecordId && right->getType() != ESM::Probe::sRecordId);
    }

    float warbandGuardDelay(const MWWorld::Ptr& actor)
    {
        if (!Warband::balancing() || !actor.getClass().isNpc() || !actor.getClass().hasInventoryStore(actor))
            return 0.f;
        auto& inventory = actor.getClass().getInventoryStore(actor);
        const auto right = inventory.getSlot(MWWorld::InventoryStore::Slot_CarriedRight);
        if (right == inventory.end() || right->getType() != ESM::Weapon::sRecordId
            || getWeaponType(right->get<ESM::Weapon>()->mBase->mData.mType)->mWeaponClass != ESM::WeaponType::Melee)
            return 0.f;
        return 0.25f * warbandWindupSeconds(actor, *right);
    }

    bool warbandCanParry(const MWWorld::Ptr& actor)
    {
        if (!actor.getClass().hasInventoryStore(actor))
            return false;
        const auto& inventory = actor.getClass().getInventoryStore(actor);
        const auto right = inventory.getSlot(MWWorld::InventoryStore::Slot_CarriedRight);
        if (right == inventory.end() || right->getType() != ESM::Weapon::sRecordId)
            return false; // fists
        const ESM::Weapon* record = right->get<ESM::Weapon>()->mBase;
        return getWeaponType(record->mData.mType)->mWeaponClass == ESM::WeaponType::Melee
            && Misc::StringUtils::lowerCase(record->mModel).find("dagger") == std::string::npos;
    }

    bool blockMeleeAttack(const MWWorld::Ptr& attacker, const MWWorld::Ptr& blocker, const MWWorld::Ptr& weapon,
        float damage, float attackStrength, const osg::Vec3f& hitPosition, int contactPart, bool brutalPowered)
    {
        const bool shielded = Warband::balancing() && carriesUsableShield(blocker);
        if (shielded && !shieldFatigueLeft(blocker))
            return false;
        const float fatigueBefore
            = shielded ? blocker.getClass().getCreatureStats(blocker).getFatigue().getCurrent() : 0.f;
        const bool blocked = resolveMeleeBlock(
            attacker, blocker, weapon, damage, attackStrength, hitPosition, contactPart, brutalPowered);
        if (blocked && shielded && !blocker.getClass().getCreatureStats(blocker).mBrutalParry)
            drainShield(blocker, fatigueBefore, damage);
        if (blocked && Warband::enabled() && !attacker.isEmpty() && attacker.getClass().isNpc())
            attacker.getClass().getCreatureStats(attacker).mWarbandRecoil
                = blocker.getClass().getCreatureStats(blocker).mBrutalParry ? 2 : 1;
        return blocked;
    }

    static bool resolveMeleeBlock(const MWWorld::Ptr& attacker, const MWWorld::Ptr& blocker,
        const MWWorld::Ptr& weapon, float damage, float attackStrength, const osg::Vec3f& hitPosition,
        int contactPart, bool brutalPowered)
    {
        auto& blockerStats = blocker.getClass().getCreatureStats(blocker);
        const bool adaptiveNpc = blocker.getClass().isNpc() && blocker != getPlayer()
            && Settings::game().mDarkMessiahNpcCombat;
        if (adaptiveNpc && !attacker.isEmpty() && (!weapon.isEmpty() || attacker.getClass().isNpc()))
        {
            const double now = MWBase::Environment::get().getWorld()->getTimeManager()->getSimulationTime();
            if (!brutalGuardBreakingAttack(attacker, attackStrength))
            {
                blockerStats.mBrutalFastPressure = now - blockerStats.mBrutalLastFastPressureAt <= 1.8
                    ? std::min(3, blockerStats.mBrutalFastPressure + 1) : 1;
                blockerStats.mBrutalLastFastPressureAt = now;
                blockerStats.mBrutalNpcCombat.observeLight(now);
                if (blockerStats.mBrutalFastPressure == 2)
                    blockerStats.mBrutalGuardReactAt = now + .12;
            }
            else
            {
                blockerStats.mBrutalHeavyPressure = now - blockerStats.mBrutalLastHeavyPressureAt <= 6.0
                    ? std::min(3, blockerStats.mBrutalHeavyPressure + 1) : 1;
                blockerStats.mBrutalLastHeavyPressureAt = now;
            }
        }
        bool carriesShield = false;
        if (blocker.getClass().hasInventoryStore(blocker))
        {
            const auto& inventory = blocker.getClass().getInventoryStore(blocker);
            const auto left = inventory.getSlot(MWWorld::InventoryStore::Slot_CarriedLeft);
            const auto right = inventory.getSlot(MWWorld::InventoryStore::Slot_CarriedRight);
            const bool handsOccupied = blockerStats.getDrawState() == DrawState::Weapon && right != inventory.end()
                && right->getType() == ESM::Weapon::sRecordId
                && Warband::occupiesBothHands(right->get<ESM::Weapon>()->mBase->mData.mType);
            carriesShield = left != inventory.end() && left->getType() == ESM::Armor::sRecordId && !handsOccupied;
        }
        // 0 fair, 1 easy, 2 simple; only the player's own blocking is ever eased.
        const int ease = Warband::enabled() && blocker == getPlayer()
            ? Settings::game().mWarbandBlockDifficulty.get()
            : 0;
        // A weapon swept through its targets is stopped by the shield it touches, raised or not,
        // and by nothing else that a shield does. An eased raised shield covers the whole front.
        const bool meshContact = !(ease > 0 && blockerStats.mBrutalBlockRaised)
            && Warband::enabled() && carriesShield && !attacker.isEmpty()
            && attacker.getClass().getCreatureStats(attacker).mWarbandBladeResolving;
        if (meshContact && contactPart != ESM::PRT_Shield)
            return false;
        const bool blockAttackBrace = adaptiveNpc && blockerStats.mBrutalBlockAttackBracing && carriesShield;
        const bool npcGuard = !meshContact && adaptiveNpc
            && ((blockerStats.mBrutalNpcGuardRequested && blockerStats.mBrutalBlockRaised) || blockAttackBrace);
        const bool playerGuard = !meshContact && blocker == getPlayer()
            && (Warband::enabled() || Settings::game().mPlayerActiveShieldBlock
                || (!carriesShield && Settings::game().mDarkMessiahSwordParry));
        if (!playerGuard && !npcGuard && !Settings::game().mBrutalMeleeGeometry)
        {
            if (brutalPowered && attacker == getPlayer() && blocker != getPlayer() && isBelowWoundedThreshold(blocker))
                return false;
            return blockVanillaMeleeAttack(attacker, blocker, weapon, damage, attackStrength);
        }
        if (!blocker.getClass().hasInventoryStore(blocker))
            return false;

        blockerStats.mBrutalPerfectShieldBlock = false;

        if (!meshContact && (blockerStats.getKnockedDown() // Used for both knockout or knockdown
            || blockerStats.getHitRecovery() || blockerStats.isParalyzed()))
            return false;

        const bool activeBlock = playerGuard || npcGuard;
        if (activeBlock && !blockerStats.mBrutalBlockRaised && !blockAttackBrace)
            return false;
        if (Warband::balancing() && !carriesShield)
        {
            // A weapon stops nothing until it has been raised into the guard.
            if (activeBlock)
            {
                if (MWBase::Environment::get().getWorld()->getTimeManager()->getSimulationTime()
                    < blockerStats.mWarbandGuardReadyAt)
                    return false;
            }
            else if (adaptiveNpc && Settings::game().mDarkMessiahNpcCombat)
                return false;
        }

        if (!meshContact && !npcGuard
            && !MWBase::Environment::get().getMechanicsManager()->isReadyToBlock(blocker))
            return false;

        if (!meshContact && adaptiveNpc
            && MWBase::Environment::get().getWorld()->getTimeManager()->getSimulationTime()
                < blockerStats.mBrutalGuardBrokenUntil)
            return false;
        if (activeBlock)
        {
            // Simple: a weapon guard stops blows from any side.
            const bool anySide = ease == 2 && !carriesShield;
            if (!anySide && !isInFrontalGuard(attacker, blocker))
            {
                if (playerGuard && blockerStats.mBrutalParry)
                    blockerStats.mBrutalParryResult = BrutalParry_Broken;
                return false;
            }
            if (Warband::enabled() && !carriesShield && !warbandCanParry(blocker))
                return false;
            if (Warband::enabled() && !carriesShield)
            {
                // A raised guard shows its direction; an NPC's brace during its own swing does not.
                if (ease > 0)
                {
                    // Any direction will do.
                }
                else if (playerGuard || blockerStats.mBrutalBlockRaised)
                {
                    const auto attack = static_cast<Warband::Direction>(
                        attacker.getClass().getCreatureStats(attacker).mWarbandAttackDir);
                    // A wrong direction lets the blow through; the guard stays up.
                    if (!Warband::blocks(static_cast<Warband::Direction>(blockerStats.mWarbandBlockDir), attack))
                        return false;
                }
                else
                {
                    // Better Block skill reads the attack more often.
                    const float read = std::clamp(
                        0.35f + blocker.getClass().getSkill(blocker, ESM::Skill::Block) / 200.f, 0.35f, 0.85f);
                    if (Misc::Rng::rollProbability(MWBase::Environment::get().getWorld()->getPrng()) >= read)
                        return false;
                }
            }
            const double now = MWBase::Environment::get().getWorld()->getTimeManager()->getSimulationTime();
            const bool timedPlayerGuard = playerGuard
                && now - std::max(blockerStats.mBrutalBlockRaisedAt, blockerStats.mWarbandGuardReadyAt) <= Settings::game().mDarkMessiahParryWindow.get();
            if (now < blockerStats.mBrutalGuardBrokenUntil
                || (npcGuard && !Warband::enabled()
                    && !hasNpcGuardImpact(attacker, blocker, hitPosition, contactPart)))
                return false;
            // A wounded NPC's guard gives way: Dark Messiah's WoundedParryBreakChance (0.5) for a
            // sword parry and WoundedBlockBreakChance (0.8) for a shield block.
            const bool wounded = npcGuard && isBrutalWoundedNpc(blocker);
            const bool belowWounded = isBelowWoundedThreshold(blocker);
            const bool adrenalineNpcBlock = brutalPowered && attacker == getPlayer() && npcGuard;
            const bool woundedGuardBreak = wounded && !isBrutalWeakMeleeStrike(attacker)
                && Misc::Rng::rollClosedProbability(MWBase::Environment::get().getWorld()->getPrng())
                    < (blockerStats.mBrutalParry ? .5f : .8f);
            // A timed player guard can deflect even when it cannot pay the
            // full charge cost. The ensuing impact still drains the reserve.
            // An adaptive NPC's raised shield absorbs an ordinary charged strike
            // while it holds enough stamina; sword parries, adrenaline blows, and
            // exhausted/wounded guards still break cleanly.
            const bool npcShieldBlock = npcGuard && carriesShield && !blockerStats.mBrutalParry;
            const bool npcCanAbsorbCharged
                = npcShieldBlock && !brutalPowered && !wounded && canAbsorbNpcChargedShield(blocker);
            const bool chargeBreaksGuard = brutalGuardBreakingAttack(attacker, attackStrength)
                && (npcGuard ? !npcCanAbsorbCharged : (!timedPlayerGuard && !canAbsorbChargedAttack(blocker)));
            if (!Warband::enabled() && (chargeBreaksGuard || woundedGuardBreak || adrenalineNpcBlock))
            {
                const bool adrenalineStopsOnGuard = adrenalineNpcBlock && !belowWounded;
                const bool adrenalinePiercesWounded = adrenalineNpcBlock && belowWounded;
                bool disarmed = false;
                const auto world = MWBase::Environment::get().getWorld();
                osg::Vec3f away = blocker.getRefData().getPosition().asVec3()
                    - attacker.getRefData().getPosition().asVec3();
                away.z() = 0.f;
                if (away.normalize() < 1e-4f)
                    away.set(0.f, 1.f, 0.f);
                if (!adrenalinePiercesWounded && attacker == getPlayer() && npcGuard && blockerStats.mBrutalParry
                    && !carriesShield && Settings::game().mBrutalEquipmentPhysics
                    && (adrenalineStopsOnGuard
                        || (chargeBreaksGuard
                            && Misc::Rng::rollProbability(world->getPrng()) < (wounded ? .30f : .10f))))
                {
                    const osg::Vec3f disarmVel = adrenalineStopsOnGuard
                        ? (away * 220.f + osg::Vec3f(0, 0, 105.f))
                        : (away * 155.f + osg::Vec3f(0, 0, 75.f));
                    disarmed = world->disarmNpcWeapon(blocker, disarmVel);
                    if (disarmed && world->isOnGround(blocker))
                        world->addActorExternalVelocity(blocker, away * (adrenalineStopsOnGuard ? 120.f : 90.f));
                }
                if (adrenalineStopsOnGuard && !disarmed)
                {
                    if (carriesShield)
                    {
                        auto& inv = blocker.getClass().getInventoryStore(blocker);
                        const auto shield = inv.getSlot(MWWorld::InventoryStore::Slot_CarriedLeft);
                        if (shield != inv.end() && shield->getType() == ESM::Armor::sRecordId)
                        {
                            int shieldHealth = shield->getClass().getItemHealth(*shield);
                            shieldHealth -= std::min(shieldHealth, std::max(1, int(damage)));
                            shield->getCellRef().setCharge(shieldHealth);
                            if (shieldHealth == 0)
                                inv.unequipItem(*shield);
                            else if (Settings::game().mBrutalEquipmentPhysics)
                            {
                                const osg::Vec3f npcLeft(away.y(), -away.x(), 0.f);
                                world->disarmNpcShield(
                                    blocker, away * 140.f + npcLeft * 210.f + osg::Vec3f(0, 0, 120.f));
                            }
                        }
                    }
                    if (world->isOnGround(blocker))
                        world->addActorExternalVelocity(blocker, away * 180.f);
                }
                spendBrutalBlockStamina(attacker, blocker, true);
                openBrutalGuard(blocker);
                if (adrenalineStopsOnGuard)
                {
                    blockerStats.mBrutalGuardBrokenUntil
                        = std::max(blockerStats.mBrutalGuardBrokenUntil, now + 1.5);
                    blockerStats.mBrutalGuardCooldownUntil
                        = std::max(blockerStats.mBrutalGuardCooldownUntil, now + 1.5);
                }
                if (disarmed && MWBase::Environment::get().getMechanicsManager()->staggerActor(blocker,
                        "brutal_npc_disarmed"))
                {
                    blockerStats.mBrutalParried = false;
                    blockerStats.mBrutalGuardBreakRecoil = false;
                }
                if (Settings::game().mBrutalCombatSounds)
                    MWBase::Environment::get().getSoundManager()->playSound3D(blocker,
                        ESM::RefId::stringRefId("Brutal Sword Contact"), 1.f, 1.f);
                if (adrenalinePiercesWounded)
                    return false;
                return disarmed || adrenalineStopsOnGuard;
            }
        }
        if (playerGuard && blockerStats.mBrutalParry)
            return parryMeleeAttack(attacker, blocker, damage, ease == 2 && !carriesShield);
        if (npcGuard && blockerStats.mBrutalParry)
        {
            auto& inventory = blocker.getClass().getInventoryStore(blocker);
            const auto right = inventory.getSlot(MWWorld::InventoryStore::Slot_CarriedRight);
            if (right == inventory.end() || right->getType() != ESM::Weapon::sRecordId)
                return false;
            MWWorld::Ptr parrying = *right;
            wearParryingWeapon(damage, parrying, blocker);
            if (!playWarbandSound(blocker, "clash") && Settings::game().mBrutalCombatSounds)
                MWBase::Environment::get().getSoundManager()->playSound3D(blocker,
                    ESM::RefId::stringRefId("Brutal Sword Contact"), 1.f, 1.f);
            spendBrutalBlockStamina(attacker, blocker, false);
            return true;
        }

        MWWorld::InventoryStore& inv = blocker.getClass().getInventoryStore(blocker);
        MWWorld::ContainerStoreIterator shield = inv.getSlot(MWWorld::InventoryStore::Slot_CarriedLeft);
        if (shield == inv.end() || shield->getType() != ESM::Armor::sRecordId)
            return false;

        if (!blocker.getRefData().getBaseNode())
            return false; // shouldn't happen

        if (activeBlock)
        {
            // Dark Messiah: the player's held shield blocks every blow from a frontal arc.
            if (!isInFrontalGuard(attacker, blocker))
                return false;
        }
        // Other blockers: only the nearest actual shield surface can block a melee hit. This rule is
        // independent of the optional accuracy setting and never turns a body hit into an RNG block.
        else if (contactPart != ESM::PRT_Shield)
            return false;
        if (!Warband::enabled() && adaptiveNpc && !npcGuard && brutalGuardBreakingAttack(attacker, attackStrength))
        {
            const bool adrenalineStopsOnShield = brutalPowered && attacker == getPlayer()
                && !isBelowWoundedThreshold(blocker);
            spendBrutalBlockStamina(attacker, blocker, true);
            openBrutalGuard(blocker);
            if (adrenalineStopsOnShield)
            {
                const double now = MWBase::Environment::get().getWorld()->getTimeManager()->getSimulationTime();
                blockerStats.mBrutalGuardBrokenUntil
                    = std::max(blockerStats.mBrutalGuardBrokenUntil, now + 1.5);
                blockerStats.mBrutalGuardCooldownUntil
                    = std::max(blockerStats.mBrutalGuardCooldownUntil, now + 1.5);
                const auto world = MWBase::Environment::get().getWorld();
                osg::Vec3f away = blocker.getRefData().getPosition().asVec3()
                    - attacker.getRefData().getPosition().asVec3();
                away.z() = 0.f;
                if (away.normalize() < 1e-4f)
                    away.set(0.f, 1.f, 0.f);
                int shieldHealth = shield->getClass().getItemHealth(*shield);
                shieldHealth -= std::min(shieldHealth, std::max(1, int(damage)));
                shield->getCellRef().setCharge(shieldHealth);
                if (shieldHealth == 0)
                    inv.unequipItem(*shield);
                else if (Settings::game().mBrutalEquipmentPhysics)
                {
                    const osg::Vec3f npcLeft(away.y(), -away.x(), 0.f);
                    world->disarmNpcShield(
                        blocker, away * 140.f + npcLeft * 210.f + osg::Vec3f(0, 0, 120.f));
                }
                if (world->isOnGround(blocker))
                    world->addActorExternalVelocity(blocker, away * 180.f);
                if (Settings::game().mBrutalCombatSounds)
                    MWBase::Environment::get().getSoundManager()->playSound3D(blocker,
                        ESM::RefId::stringRefId("Brutal Sword Contact"), 1.f, 1.f);
                return true;
            }
            return false;
        }
        if (!activeBlock && brutalPowered && attacker == getPlayer() && blocker != getPlayer()
            && isBelowWoundedThreshold(blocker))
            return false;
        const MWWorld::Store<ESM::GameSetting>& gmst
            = MWBase::Environment::get().getESMStore()->get<ESM::GameSetting>();
        {
            MWBase::SoundManager* sndMgr = MWBase::Environment::get().getSoundManager();
            if (Settings::game().mBrutalCombatSounds)
            {
                // Dark Messiah has shield sounds for metal and wood. Morrowind records no
                // material, so match the metal families also used for sparks.
                const auto* armor = shield->get<ESM::Armor>()->mBase;
                const std::string name
                    = Misc::StringUtils::lowerCase(armor->mId.getRefIdString() + " " + armor->mModel);
                bool metal = false;
                for (std::string_view family : { "iron", "steel", "silver", "ebony", "dwemer", "dwarven", "daedric",
                         "adamantium", "orcish" })
                    metal = metal || name.find(family) != std::string::npos;
                // Weapon blows against Dark Messiah's held player guard use Sword_on_Sword.
                const char* id = activeBlock && !weapon.isEmpty() ? "Brutal Sword Contact"
                    : metal                                       ? "Brutal Shield Metal"
                                                                  : "Brutal Shield Wood";
                sndMgr->playSound3D(blocker, ESM::RefId::stringRefId(id), 1.0f, 1.0f);
            }
            else
            {
                const ESM::RefId skill = shield->getClass().getEquipmentSkill(*shield);
                if (skill == ESM::Skill::LightArmor)
                    sndMgr->playSound3D(blocker, ESM::RefId::stringRefId("Light Armor Hit"), 1.0f, 1.0f);
                else if (skill == ESM::Skill::MediumArmor)
                    sndMgr->playSound3D(blocker, ESM::RefId::stringRefId("Medium Armor Hit"), 1.0f, 1.0f);
                else if (skill == ESM::Skill::HeavyArmor)
                    sndMgr->playSound3D(blocker, ESM::RefId::stringRefId("Heavy Armor Hit"), 1.0f, 1.0f);
            }

            // Reduce shield durability by incoming damage
            int shieldhealth = shield->getClass().getItemHealth(*shield);

            shieldhealth -= std::min(shieldhealth, int(damage));
            shield->getCellRef().setCharge(shieldhealth);
            if (shieldhealth == 0)
                inv.unequipItem(*shield);
            // Reduce blocker fatigue
            static const float fFatigueBlockBase = gmst.find("fFatigueBlockBase")->mValue.getFloat();
            static const float fFatigueBlockMult = gmst.find("fFatigueBlockMult")->mValue.getFloat();
            static const float fWeaponFatigueBlockMult = gmst.find("fWeaponFatigueBlockMult")->mValue.getFloat();
            MWMechanics::DynamicStat<float> fatigue = blockerStats.getFatigue();
            float normalizedEncumbrance = blocker.getClass().getNormalizedEncumbrance(blocker);
            normalizedEncumbrance = std::min(1.f, normalizedEncumbrance);
            float fatigueLoss = fFatigueBlockBase + normalizedEncumbrance * fFatigueBlockMult;
            if (!weapon.isEmpty())
                fatigueLoss += weapon.getClass().getWeight(weapon) * attackStrength * fWeaponFatigueBlockMult;
            // Disabling the replacement stamina system restores Morrowind's
            // original shield-block cost instead of making shield impacts free.
            if (isBrutalWeakMeleeStrike(attacker))
                spendBrutalBlockStamina(attacker, blocker, false, false, activeBlock);
            else if (!brutalCombatStaminaEnabled()
                || (!activeBlock && !adaptiveNpc
                    && !(attacker == getPlayer() && Settings::game().mBrutalEnabled)))
            {
                recordBrutalGuardBlock(attacker, blocker);
                fatigue.setCurrent(fatigue.getCurrent() - fatigueLoss);
                blockerStats.setFatigue(fatigue);
            }
            else
                spendBrutalBlockStamina(
                    attacker, blocker, brutalGuardBreakingAttack(attacker, attackStrength), false, activeBlock);

            if (activeBlock)
            {
                blockerStats.mBrutalBlockImpact = true; // Held-block impact instead of the vanilla shield recoil.
                // A shield raised within the parry/clinch window before the blow is a perfect block.
                const double now = MWBase::Environment::get().getWorld()->getTimeManager()->getSimulationTime();
                blockerStats.mBrutalPerfectShieldBlock
                    = now - std::max(blockerStats.mBrutalBlockRaisedAt, blockerStats.mWarbandGuardReadyAt) <= Settings::game().mDarkMessiahParryWindow.get();
            }
            else
                blockerStats.setBlock(true);

            if (blocker == getPlayer())
                blocker.getClass().skillUsageSucceeded(blocker, ESM::Skill::Block, ESM::Skill::Block_Success);

            return true;
        }
    }

    void applyBrutalNpcGuardBreakerHit(const MWWorld::Ptr& attacker, const MWWorld::Ptr& target, bool isBash,
        const osg::Vec3f& pushDirection)
    {
        auto& env = MWBase::Environment::get();
        auto world = env.getWorld();
        auto& targetStats = target.getClass().getCreatureStats(target);
        const bool isPlayer = target == getPlayer();
        const bool godmode = isPlayer && world->getGodModeState();
        const double now = world->getTimeManager()->getSimulationTime();

        const bool targetGuarding = (isPlayer || (target.getClass().isNpc() && Settings::game().mDarkMessiahNpcCombat))
            && (targetStats.mBrutalBlockRaised || targetStats.mBrutalBlockAttackBracing)
            && now >= targetStats.mBrutalGuardBrokenUntil && isInFrontalGuard(attacker, target);
        bool carriesShield = false;
        if (target.getClass().hasInventoryStore(target))
        {
            const auto& inv = target.getClass().getInventoryStore(target);
            const auto left = inv.getSlot(MWWorld::InventoryStore::Slot_CarriedLeft);
            const auto right = inv.getSlot(MWWorld::InventoryStore::Slot_CarriedRight);
            const bool twoHanded = targetStats.getDrawState() == DrawState::Weapon && right != inv.end()
                && right->getType() == ESM::Weapon::sRecordId
                && Warband::occupiesBothHands(right->get<ESM::Weapon>()->mBase->mData.mType);
            carriesShield = left != inv.end() && left->getType() == ESM::Armor::sRecordId && !twoHanded;
        }
        const bool timedShieldBlock = isPlayer && targetGuarding && carriesShield && !targetStats.mBrutalParry
            && (now - std::max(targetStats.mBrutalBlockRaisedAt, targetStats.mWarbandGuardReadyAt) <= Settings::game().mDarkMessiahParryWindow.get());

        auto spendTargetFatigue = [&](float amount) {
            if (godmode || amount <= 0.f)
                return;
            auto fatigue = targetStats.getFatigue();
            fatigue.setCurrent(std::max(0.f, fatigue.getCurrent() - amount));
            targetStats.setFatigue(fatigue);
        };

        const float fullPushSpeed = isBash ? 440.f : 540.f;
        const float timedPushSpeed = isBash ? 220.f : 260.f;

        auto sndMgr = env.getSoundManager();
        if (timedShieldBlock)
        {
            // Timed shield block softens bash/kick: absorbs HP damage and avoids guard break,
            // while still applying moderate stamina cost and a shorter braced pushback (no clinch).
            if (Settings::game().mBrutalCombatSounds)
            {
                if (!sndMgr->playSound3D(target, ESM::RefId::stringRefId("Heavy Armor Hit"), 1.f, 1.f))
                    sndMgr->playSound3D(target, ESM::RefId::stringRefId("Brutal Sword Contact"), 1.f, 1.f);
            }
            const float cost = brutalCombatStaminaEnabled()
                ? defenderBlockStaminaCost(target, 1.5f / 9.f)
                : 15.f;
            spendTargetFatigue(cost);
            if (!godmode && targetStats.getFatigue().getCurrent() <= 0.f)
                openBrutalGuard(target);
            else
            {
                targetStats.mBrutalBlockImpact = true;
                targetStats.mBrutalPerfectShieldBlock = false;
                if (isPlayer)
                    env.getLuaManager()->perfectShieldBlock(target, attacker, nextCombatAttackId());
            }
            if (!godmode)
                world->addActorExternalVelocity(target, pushDirection * timedPushSpeed);
            target.getClass().skillUsageSucceeded(target, ESM::Skill::Block, ESM::Skill::Block_Success);
            return;
        }

        if (isPlayer && !godmode)
            targetStats.mBrutalInterruptMelee = true;

        if (targetGuarding)
        {
            // Passive held shield block or weapon parry: bash/kick knocks the guard open,
            // drains heavy stamina, pushes the player back strongly, and deals small HP impact (no clinch).
            if (Settings::game().mBrutalCombatSounds)
            {
                if (isBash)
                {
                    if (!sndMgr->playSound3D(target, ESM::RefId::stringRefId("Heavy Armor Hit"), 1.f, 1.f))
                        sndMgr->playSound3D(target, ESM::RefId::stringRefId("Brutal Sword Contact"), 1.f, 1.f);
                }
                else
                    sndMgr->playSound3D(target, ESM::RefId::stringRefId("Brutal Kick Hit"), 1.f, 1.f);
            }
            const float cost = brutalCombatStaminaEnabled()
                ? defenderBlockStaminaCost(target, 2.5f / 9.f)
                : 28.f;
            spendTargetFatigue(cost);
            openBrutalGuard(target);
            if (!godmode)
            {
                if (!isBash && isPlayer)
                    world->applyNpcKick(target,
                        pushDirection * fullPushSpeed + osg::Vec3f(0.f, 0.f, fullPushSpeed * .35f), attacker, false);
                else
                    world->addActorExternalVelocity(target, pushDirection * fullPushSpeed);
                env.getLuaManager()->onHit(attacker, target, {}, {}, -1, 1.f, isBash ? 7.f : 6.f, true,
                    getMeleeTorsoPosition(target), true, DamageSourceType::Melee, 0, false, false, -1, false,
                    nullptr, false, false, Settings::game().mBrutalCombatSounds);
            }
            return;
        }

        // Open (unblocked) impact: small HP damage, fatigue shock, and strong physical pushback.
        if (Settings::game().mBrutalCombatSounds)
        {
            if (isBash)
            {
                if (!sndMgr->playSound3D(target, ESM::RefId::stringRefId("Heavy Armor Hit"), 1.f, 1.f))
                    sndMgr->playSound3D(target, ESM::RefId::stringRefId("Brutal Kick Hit"), 1.f, 1.f);
            }
            else
                sndMgr->playSound3D(target, ESM::RefId::stringRefId("Brutal Kick Hit"), 1.f, 1.f);
        }
        if (godmode)
            return;
        spendTargetFatigue(20.f);
        if (!isBash && isPlayer)
            world->applyNpcKick(target,
                pushDirection * fullPushSpeed + osg::Vec3f(0.f, 0.f, fullPushSpeed * .35f), attacker, false);
        else
            world->addActorExternalVelocity(target, pushDirection * fullPushSpeed);
        if (!isPlayer)
            env.getMechanicsManager()->staggerActor(target, isBash ? "brutal_hit" : "brutal_push_front");
        env.getLuaManager()->onHit(attacker, target, {}, {}, -1, 1.f, isBash ? 7.f : 6.f, true,
            getMeleeTorsoPosition(target), true, DamageSourceType::Melee, 0, false, false, -1, false,
                    nullptr, false, false, Settings::game().mBrutalCombatSounds);
    }

    bool isNormalWeapon(const MWWorld::Ptr& weapon)
    {
        if (weapon.isEmpty())
            return false;

        const int flags = weapon.get<ESM::Weapon>()->mBase->mData.mFlags;
        bool isSilver = flags & ESM::Weapon::Silver;
        bool isMagical = flags & ESM::Weapon::Magical;
        bool isEnchanted = !weapon.getClass().getEnchantment(weapon).empty();

        return !isSilver && !isMagical && (!isEnchanted || !Settings::game().mEnchantedWeaponsAreMagical);
    }

    void resistNormalWeapon(
        const MWWorld::Ptr& actor, const MWWorld::Ptr& attacker, const MWWorld::Ptr& weapon, float& damage)
    {
        if (weapon.isEmpty() || !isNormalWeapon(weapon))
            return;

        const MWMechanics::MagicEffects& effects = actor.getClass().getCreatureStats(actor).getMagicEffects();
        const float resistance = effects.getOrDefault(ESM::MagicEffect::ResistNormalWeapons).getMagnitude() / 100.f;
        const float weakness = effects.getOrDefault(ESM::MagicEffect::WeaknessToNormalWeapons).getMagnitude() / 100.f;

        damage *= 1.f - std::min(1.f, resistance - weakness);

        if (resistance - weakness >= 1.f && attacker == getPlayer())
            MWBase::Environment::get().getWindowManager()->messageBox("#{sMagicTargetResistsWeapons}");
    }

    void applyWerewolfDamageMult(const MWWorld::Ptr& actor, const MWWorld::Ptr& weapon, float& damage)
    {
        if (damage == 0 || weapon.isEmpty() || !actor.getClass().isNpc())
            return;

        const int flags = weapon.get<ESM::Weapon>()->mBase->mData.mFlags;
        bool isSilver = flags & ESM::Weapon::Silver;

        if (isSilver && actor.getClass().getNpcStats(actor).isWerewolf())
        {
            const MWWorld::ESMStore& store = *MWBase::Environment::get().getESMStore();
            damage *= store.get<ESM::GameSetting>().find("fWereWolfSilverWeaponDamageMult")->mValue.getFloat();
        }
    }

    namespace
    {
        // A held Dark Messiah guard (the player's, or an adaptive NPC's raised guard)
        // also meets projectiles from its frontal arc. A shield stops arrows, bolts and
        // thrown weapons. A weapon guard turns thrown weapons, and arrows or bolts only
        // when it was raised within the parry window. Missiles cost the blocker half a light
        // guard impact and the shooter nothing.
        // Half the cost of an ordinary blocked blow: a guard can hold out under a volley.
        constexpr float projectileBlockStaminaFraction = 1.f / 18.f;

        bool isMetalShield(const ESM::Armor& armor)
        {
            const std::string name = Misc::StringUtils::lowerCase(armor.mId.getRefIdString() + " " + armor.mModel);
            for (std::string_view family : { "iron", "steel", "silver", "ebony", "dwemer", "dwarven", "daedric",
                     "adamantium", "orcish", "imperial", "templar", "dragonscale", "indoril", "her_hand", "glass" })
                if (name.find(family) != std::string::npos)
                    return true;
            return false;
        }

        bool canBlockProjectile(const MWWorld::Ptr& blocker)
        {
            if (!blocker.getClass().isActor() || !blocker.getClass().hasInventoryStore(blocker))
                return false;
            const auto& stats = blocker.getClass().getCreatureStats(blocker);
            const bool npcGuard = blocker.getClass().isNpc() && Settings::game().mDarkMessiahNpcCombat
                && stats.mBrutalNpcGuardRequested;
            const double now = MWBase::Environment::get().getWorld()->getTimeManager()->getSimulationTime();
            return stats.mBrutalBlockRaised && (blocker == getPlayer() || npcGuard) && !stats.isDead()
                && !stats.getKnockedDown() && !stats.getHitRecovery() && !stats.isParalyzed()
                && now >= stats.mBrutalGuardBrokenUntil;
        }

        // A Warband shield is solid to missiles whether or not it is raised.
        bool hasSolidShield(const MWWorld::Ptr& blocker)
        {
            if (!Warband::enabled() || !blocker.getClass().isActor() || !blocker.getClass().hasInventoryStore(blocker))
                return false;
            const auto& stats = blocker.getClass().getCreatureStats(blocker);
            const auto& inventory = blocker.getClass().getInventoryStore(blocker);
            const auto shield = inventory.getSlot(MWWorld::InventoryStore::Slot_CarriedLeft);
            return !stats.isDead() && shield != inventory.end() && shield->getType() == ESM::Armor::sRecordId
                && shieldFatigueLeft(blocker);
        }

        ProjectileOutcome blockProjectileUnpaid(const MWWorld::Ptr& attacker, const MWWorld::Ptr& blocker,
            const MWWorld::Ptr& projectile, float damage,
            const std::pair<osg::Vec3f, osg::Vec3f>* flight, bool shieldHit)
        {
            constexpr ProjectileOutcome unblocked = ProjectileOutcome::Body;
            const bool solid = shieldHit && hasSolidShield(blocker);
            if (attacker.isEmpty() || (!solid && !canBlockProjectile(blocker)))
                return unblocked;
            const bool frontal = flight ? isInFrontalGuard(blocker, flight->first - flight->second)
                                        : isInFrontalGuard(attacker, blocker);
            if (!solid && !frontal)
                return unblocked;
            auto& stats = blocker.getClass().getCreatureStats(blocker);
            const bool player = blocker == getPlayer();
            const double now = MWBase::Environment::get().getWorld()->getTimeManager()->getSimulationTime();

            auto& inventory = blocker.getClass().getInventoryStore(blocker);
            const auto* projectileType = getWeaponType(projectile.get<ESM::Weapon>()->mBase->mData.mType);
            const bool thrown = projectileType->mWeaponClass == ESM::WeaponType::Thrown;
            ProjectileOutcome outcome = ProjectileOutcome::Parried;
            auto sounds = MWBase::Environment::get().getSoundManager();
            if (stats.mBrutalParry)
            {
                const bool timed = now - stats.mBrutalBlockRaisedAt <= Settings::game().mDarkMessiahParryWindow.get();
                if (!thrown && !timed)
                    return unblocked;
                const auto right = inventory.getSlot(MWWorld::InventoryStore::Slot_CarriedRight);
                if (right == inventory.end() || right->getType() != ESM::Weapon::sRecordId)
                    return unblocked;
                MWWorld::Ptr parrying = *right;
                wearParryingWeapon(damage, parrying, blocker);
                if (Settings::game().mBrutalCombatSounds)
                    sounds->playSound3D(blocker, ESM::RefId::stringRefId("Brutal Sword Contact"), 1.f, 1.f);
                if (player)
                    stats.mBrutalParryResult = timed ? BrutalParry_Timed : BrutalParry_Parried;
            }
            else
            {
                const auto shield = inventory.getSlot(MWWorld::InventoryStore::Slot_CarriedLeft);
                if (shield == inventory.end() || shield->getType() != ESM::Armor::sRecordId)
                    return unblocked;
                // A physical missile is stopped only by actually striking the shield, unless the
                // player's blocking is eased: then a raised shield covers the whole front.
                const bool covers = player && Warband::enabled() && frontal && canBlockProjectile(blocker)
                    && Settings::game().mWarbandBlockDifficulty.get() > 0;
                if (flight != nullptr && !shieldHit && !covers)
                    return unblocked;
                const auto* armor = shield->get<ESM::Armor>()->mBase;
                const bool metal = isMetalShield(*armor);
                outcome = metal ? ProjectileOutcome::MetalShield : ProjectileOutcome::Shield;
                if (Settings::game().mBrutalCombatSounds)
                {
                    sounds->playSound3D(blocker,
                        ESM::RefId::stringRefId(metal ? "Brutal Shield Metal" : "Brutal Shield Wood"), 1.f, 1.f);
                }
                else
                {
                    const ESM::RefId skill = shield->getClass().getEquipmentSkill(*shield);
                    const char* id = skill == ESM::Skill::LightArmor ? "Light Armor Hit"
                        : skill == ESM::Skill::MediumArmor           ? "Medium Armor Hit"
                                                                     : "Heavy Armor Hit";
                    sounds->playSound3D(blocker, ESM::RefId::stringRefId(id), 1.f, 1.f);
                }
                int shieldHealth = shield->getClass().getItemHealth(*shield);
                shieldHealth -= std::min(shieldHealth, int(damage));
                shield->getCellRef().setCharge(shieldHealth);
                if (shieldHealth == 0)
                    inventory.unequipItem(*shield);
            }
            ++stats.mBrutalGuardBlocks;
            if (brutalCombatStaminaEnabled()
                && !(player && MWBase::Environment::get().getWorld()->getGodModeState()))
            {
                auto fatigue = stats.getFatigue();
                fatigue.setCurrent(std::max(
                    0.f, fatigue.getCurrent() - defenderBlockStaminaCost(blocker, projectileBlockStaminaFraction, false)));
                stats.setFatigue(fatigue);
                if (fatigue.getCurrent() <= 0.f)
                    openBrutalGuard(blocker);
            }
            stats.mBrutalPerfectShieldBlock = false;
            if (player)
            {
                stats.mBrutalBlockImpact = true;
                blocker.getClass().skillUsageSucceeded(blocker, ESM::Skill::Block, ESM::Skill::Block_Success);
            }
            return outcome;
        }

        ProjectileOutcome blockProjectile(const MWWorld::Ptr& attacker, const MWWorld::Ptr& blocker,
            const MWWorld::Ptr& projectile, float damage,
            const std::pair<osg::Vec3f, osg::Vec3f>* flight, bool shieldHit)
        {
            const bool shielded = Warband::balancing() && carriesUsableShield(blocker);
            if (shielded && !shieldFatigueLeft(blocker))
                return ProjectileOutcome::Body;
            const float fatigueBefore
                = shielded ? blocker.getClass().getCreatureStats(blocker).getFatigue().getCurrent() : 0.f;
            const auto outcome = blockProjectileUnpaid(attacker, blocker, projectile, damage, flight, shieldHit);
            if (shielded && outcome != ProjectileOutcome::Body
                && !blocker.getClass().getCreatureStats(blocker).mBrutalParry)
                drainShield(blocker, fatigueBefore, damage);
            return outcome;
        }
    }

    bool canInterceptProjectileWithShield(const MWWorld::Ptr& blocker)
    {
        if (hasSolidShield(blocker))
            return true;
        if (!canBlockProjectile(blocker) || isBrutalClinchProtected(blocker)
            || blocker.getClass().getCreatureStats(blocker).mBrutalParry)
            return false;
        const auto& inventory = blocker.getClass().getInventoryStore(blocker);
        const auto shield = inventory.getSlot(MWWorld::InventoryStore::Slot_CarriedLeft);
        return shield != inventory.end() && shield->getType() == ESM::Armor::sRecordId;
    }

    bool physicalProjectiles()
    {
        return Settings::game().mBrutalEnabled && Settings::game().mBrutalDynamicProps;
    }

    bool isMissileItem(const MWWorld::Ptr& item)
    {
        if (item.isEmpty() || item.getType() != ESM::Weapon::sRecordId)
            return false;
        const auto weaponClass = getWeaponType(item.get<ESM::Weapon>()->mBase->mData.mType)->mWeaponClass;
        return weaponClass == ESM::WeaponType::Ammo || weaponClass == ESM::WeaponType::Thrown;
    }

    namespace
    {
        std::uint64_t sLastCombatAttackId = 0;
    }

    std::uint64_t nextCombatAttackId()
    {
        return ++sLastCombatAttackId;
    }

    std::uint64_t getLastCombatAttackId()
    {
        return sLastCombatAttackId;
    }

    void restoreCombatAttackId(std::uint64_t id)
    {
        sLastCombatAttackId = std::max(sLastCombatAttackId, id);
    }

    bool supportsRangedFinisher(int weaponType)
    {
        return weaponType == ESM::Weapon::MarksmanBow || weaponType == ESM::Weapon::MarksmanCrossbow
            || getWeaponType(weaponType)->mWeaponClass == ESM::WeaponType::Thrown;
    }

    static float bowDrawPower(float draw)
    {
        // A snap shot is useful up close, with most of the extra power coming near full draw.
        return std::lerp(.45f, 1.f, draw * draw);
    }

    static float thrownDrawPower(float draw)
    {
        // Under real gravity (0.85g vs vanilla 0.1g), a quick throw still needs enough speed to
        // cross a room, while winding up flattens the arc and extends effective range.
        return std::lerp(.65f, 1.f, draw);
    }

    float getProjectileLaunchSpeed(bool thrown, float attackStrength, bool playerBow)
    {
        const auto& gmst = MWBase::Environment::get().getESMStore()->get<ESM::GameSetting>();
        const float minimum
            = gmst.find(thrown ? "fThrownWeaponMinSpeed" : "fProjectileMinSpeed")->mValue.getFloat();
        const float maximum
            = gmst.find(thrown ? "fThrownWeaponMaxSpeed" : "fProjectileMaxSpeed")->mValue.getFloat();
        const float strength = std::clamp(attackStrength, 0.f, 1.f);
        const bool physical = physicalProjectiles();
        if (thrown && physical)
            return maximum * thrownDrawPower(strength) * Settings::game().mBrutalThrownSpeed;
        float speed = playerBow && physical ? maximum * bowDrawPower(strength)
                                            : std::lerp(minimum, maximum, strength);
        if (!thrown && physical)
            speed *= Settings::game().mBrutalProjectileSpeed;
        return speed;
    }

    float getProjectileGravity()
    {
        const float g = Constants::GravityConst * Constants::UnitsPerMeter;
        return g * (physicalProjectiles() ? Settings::game().mBrutalProjectileGravity.get() : 0.1f);
    }

    ProjectileOutcome projectileHit(const MWWorld::Ptr& attacker, const MWWorld::Ptr& victim, MWWorld::Ptr weapon,
        const MWWorld::Ptr& projectile, const osg::Vec3f& hitPosition, float attackStrength,
        const std::pair<osg::Vec3f, osg::Vec3f>* flight, std::uint64_t attackId, bool finisherHit,
        const MWRender::ProjectileContact* contact, bool shieldHit, float kineticEnergyScale)
    {
        if (isBrutalClinchProtected(victim))
            return ProjectileOutcome::Missed;
        MWBase::World* world = MWBase::Environment::get().getWorld();
        const MWWorld::Store<ESM::GameSetting>& gmst = world->getStore().get<ESM::GameSetting>();

        bool validVictim = !victim.isEmpty() && victim.getClass().isActor();

        ESM::RefId weaponSkill = ESM::Skill::Marksman;
        if (!weapon.isEmpty())
            weaponSkill = weapon.getClass().getEquipmentSkill(weapon);

        // Spears are only ever projectiles when thrown: a thrust, practising Marksman.
        const bool thrownSpear = !projectile.isEmpty() && projectile.getType() == ESM::Weapon::sRecordId
            && projectile.get<ESM::Weapon>()->mBase->mData.mType == ESM::Weapon::SpearTwoWide;
        if (thrownSpear)
            weaponSkill = ESM::Skill::Marksman;

        float damage = 0.f;
        const auto wear = [&](bool hit) {
            if (!thrownSpear)
                return reduceWeaponCondition(damage, hit, weapon, attacker);
            // A thrown spear is worn by its hit but never broken: it can be picked up again.
            if (!hit || (attacker == getPlayer() && world->getGodModeState()))
                return;
            const float mult = gmst.find("fWeaponDamageMult")->mValue.getFloat();
            const int health = weapon.getClass().getItemHealth(weapon);
            weapon.getCellRef().setCharge(std::max(1, health - static_cast<int>(std::max(1.f, mult * damage))));
        };
        if (validVictim)
        {
            if (attacker == getPlayer())
                MWBase::Environment::get().getWindowManager()->setEnemy(victim);

            int skillValue = static_cast<int>(attacker.getClass().getSkill(attacker, weaponSkill));

            if (!Settings::game().mMeleeContactAlwaysHits
                && Misc::Rng::roll0to99(world->getPrng()) >= getHitChance(attacker, victim, skillValue))
            {
                MWBase::Environment::get().getLuaManager()->onHit(attacker, victim, weapon, projectile, 0,
                    attackStrength, damage, false, hitPosition, false, MWMechanics::DamageSourceType::Ranged);
                wear(false);
                return ProjectileOutcome::Missed;
            }

            const bool playerBow = physicalProjectiles() && attacker == getPlayer()
                && projectile.get<ESM::Weapon>()->mBase->mData.mType == ESM::Weapon::Arrow;
            const float strength = playerBow ? 1.f : attackStrength;
            if (thrownSpear)
                damage = weapon.get<ESM::Weapon>()->mBase->mData.mThrust[1];
            else
            {
                const auto& attack = weapon.get<ESM::Weapon>()->mBase->mData.mChop;
                damage = attack[0] + (attack[1] - attack[0]) * strength; // Bow/crossbow damage
            }
            if (!thrownSpear)
            {
                // Arrow/bolt damage
                // NB in case of thrown weapons, we are applying the damage twice since projectile == weapon
                const auto& attack = projectile.get<ESM::Weapon>()->mBase->mData.mChop;
                damage += attack[0] + (attack[1] - attack[0]) * strength;
            }
            // A short draw also hurts less with weapon records that have flat damage ranges.
            if (playerBow)
                damage *= bowDrawPower(attackStrength);
            adjustWeaponDamage(damage, weapon, attacker);
            if (physicalProjectiles())
                damage *= std::clamp(kineticEnergyScale, 0.f, 1.f);

            if (const ProjectileOutcome blocked = blockProjectile(attacker, victim, projectile, damage, flight, shieldHit);
                blocked != ProjectileOutcome::Body)
            {
                wear(true);
                MWBase::Environment::get().getLuaManager()->onHit(attacker, victim, weapon, projectile, 0,
                    attackStrength, 0.f, true, hitPosition, true, MWMechanics::DamageSourceType::Ranged, 0, false,
                    true);
                return blocked;
            }

            if (shieldHit)
                return ProjectileOutcome::Missed;

            // A humanoid's broad collision shape also covers empty space around the visible body.
            if (flight && !contact && victim.getClass().isNpc() && victim != getPlayer() && world->getAnimation(victim))
            {
                wear(false);
                MWBase::Environment::get().getLuaManager()->onHit(attacker, victim, weapon, projectile, 0,
                    attackStrength, 0.f, true, hitPosition, false, MWMechanics::DamageSourceType::Ranged);
                return ProjectileOutcome::Missed;
            }
        }

        wear(validVictim);

        if (validVictim)
        {
            if (weapon == projectile || Settings::game().mOnlyAppropriateAmmunitionBypassesResistance
                || isNormalWeapon(weapon))
                resistNormalWeapon(victim, attacker, projectile, damage);
            applyWerewolfDamageMult(victim, projectile, damage);

            if (attacker == getPlayer())
                attacker.getClass().skillUsageSucceeded(attacker, weaponSkill, ESM::Skill::Weapon_SuccessfulHit);

            const MWMechanics::AiSequence& sequence = victim.getClass().getCreatureStats(victim).getAiSequence();
            bool unaware = attacker == getPlayer() && !sequence.isInCombat()
                && !MWBase::Environment::get().getMechanicsManager()->awarenessCheck(attacker, victim);
            bool knockedDown = victim.getClass().getCreatureStats(victim).getKnockedDown();
            if (knockedDown || unaware)
            {
                static const float fCombatKODamageMult = gmst.find("fCombatKODamageMult")->mValue.getFloat();
                damage *= fCombatKODamageMult;
                if (!knockedDown)
                    MWBase::Environment::get().getSoundManager()->playSound3D(
                        victim, ESM::RefId::stringRefId("critical damage"), 1.0f, 1.0f);
            }
        }

        // Apply "On hit" effect of the projectile
        const osg::Vec3f& impactPosition = contact ? contact->mPosition : hitPosition;
        bool appliedEnchantment = applyOnStrikeEnchantment(attacker, victim, projectile, impactPosition, true, validVictim);

        if (validVictim)
        {
            // Non-enchanted arrows shot at enemies have a chance to turn up in their inventory.
            // Physical missiles are kept by the projectile manager, which shows them stuck in the body.
            if (victim != getPlayer() && !appliedEnchantment && !physicalProjectiles())
            {
                static const float fProjectileThrownStoreChance
                    = gmst.find("fProjectileThrownStoreChance")->mValue.getFloat();
                if (Misc::Rng::rollProbability(world->getPrng()) < fProjectileThrownStoreChance / 100.f)
                    victim.getClass().getContainerStore(victim).add(projectile, 1);
            }

            const int part = contact && contact->mPart >= 0 ? contact->mPart : finisherHit ? ESM::PRT_Head : -1;
            MWBase::Environment::get().getLuaManager()->onHit(attacker, victim, weapon, projectile, 0, attackStrength,
                damage, true, impactPosition, true, MWMechanics::DamageSourceType::Ranged, attackId, finisherHit,
                false, part, false, contact ? &contact->mNormal : nullptr, false, appliedEnchantment);
            return ProjectileOutcome::Body;
        }
        return ProjectileOutcome::NoActor;
    }

    float getHitChance(const MWWorld::Ptr& attacker, const MWWorld::Ptr& victim, int skillValue)
    {
        MWMechanics::CreatureStats& stats = attacker.getClass().getCreatureStats(attacker);
        const MWMechanics::MagicEffects& mageffects = stats.getMagicEffects();

        MWBase::World* world = MWBase::Environment::get().getWorld();
        const MWWorld::Store<ESM::GameSetting>& gmst = world->getStore().get<ESM::GameSetting>();

        float defenseTerm = 0;
        MWMechanics::CreatureStats& victimStats = victim.getClass().getCreatureStats(victim);
        if (victimStats.getFatigue().getCurrent() >= 0)
        {
            // Maybe we should keep an aware state for actors updated every so often instead of testing every time
            bool unaware = (!victimStats.getAiSequence().isInCombat()) && (attacker == getPlayer())
                && (!MWBase::Environment::get().getMechanicsManager()->awarenessCheck(attacker, victim));
            if (!(victimStats.getKnockedDown() || victimStats.isParalyzed() || unaware))
            {
                defenseTerm = victimStats.getEvasion();
            }
            static const float fCombatInvisoMult = gmst.find("fCombatInvisoMult")->mValue.getFloat();
            defenseTerm += std::min(100.f,
                fCombatInvisoMult
                    * victimStats.getMagicEffects().getOrDefault(ESM::MagicEffect::Chameleon).getMagnitude());
            defenseTerm += std::min(100.f,
                fCombatInvisoMult
                    * victimStats.getMagicEffects().getOrDefault(ESM::MagicEffect::Invisibility).getMagnitude());
        }
        float attackTerm = skillValue + (stats.getAttribute(ESM::Attribute::Agility).getModified() / 5.0f)
            + (stats.getAttribute(ESM::Attribute::Luck).getModified() / 10.0f);
        attackTerm *= stats.getFatigueTerm();
        attackTerm += mageffects.getOrDefault(ESM::MagicEffect::FortifyAttack).getMagnitude()
            - mageffects.getOrDefault(ESM::MagicEffect::Blind).getMagnitude();

        return round(attackTerm - defenseTerm);
    }

    void applyElementalShields(const MWWorld::Ptr& attacker, const MWWorld::Ptr& victim)
    {
        // Don't let elemental shields harm the player in god mode.
        bool godmode = attacker == getPlayer() && MWBase::Environment::get().getWorld()->getGodModeState();
        if (godmode)
            return;
        auto& prng = MWBase::Environment::get().getWorld()->getPrng();
        static const std::array<ESM::RefId, 3> elementalShieldEffects{ ESM::MagicEffect::FireShield,
            ESM::MagicEffect::LightningShield, ESM::MagicEffect::FrostShield };
        for (const auto elementalShieldEffect : elementalShieldEffects)
        {
            float magnitude = victim.getClass()
                                  .getCreatureStats(victim)
                                  .getMagicEffects()
                                  .getOrDefault(elementalShieldEffect)
                                  .getMagnitude();

            if (!magnitude)
                continue;

            CreatureStats& attackerStats = attacker.getClass().getCreatureStats(attacker);
            float saveTerm = attacker.getClass().getSkill(attacker, ESM::Skill::Destruction)
                + 0.2f * attackerStats.getAttribute(ESM::Attribute::Willpower).getModified()
                + 0.1f * attackerStats.getAttribute(ESM::Attribute::Luck).getModified();

            float fatigueMax = attackerStats.getFatigue().getModified();
            float fatigueCurrent = attackerStats.getFatigue().getCurrent();

            float normalisedFatigue = floor(fatigueMax) == 0 ? 1 : std::max(0.0f, (fatigueCurrent / fatigueMax));

            saveTerm *= 1.25f * normalisedFatigue;

            float x = std::max(0.f, saveTerm - Misc::Rng::roll0to99(prng));

            ESM::RefId element = ESM::MagicEffect::FireDamage;
            if (elementalShieldEffect == ESM::MagicEffect::LightningShield)
                element = ESM::MagicEffect::ShockDamage;
            if (elementalShieldEffect == ESM::MagicEffect::FrostShield)
                element = ESM::MagicEffect::FrostDamage;

            float elementResistance
                = MWMechanics::getEffectResistanceAttribute(element, &attackerStats.getMagicEffects());

            x = std::min(100.f, x + elementResistance);

            static const float fElementalShieldMult = MWBase::Environment::get()
                                                          .getESMStore()
                                                          ->get<ESM::GameSetting>()
                                                          .find("fElementalShieldMult")
                                                          ->mValue.getFloat();
            x = fElementalShieldMult * magnitude * (1.f - 0.01f * x);

            // Note swapped victim and attacker, since the attacker takes the damage here.
            x = scaleDamage(x, victim, attacker);

            MWMechanics::DynamicStat<float> health = attackerStats.getHealth();
            health.setCurrent(health.getCurrent() - x);
            attackerStats.setHealth(health);

            MWBase::Environment::get().getSoundManager()->playSound3D(
                attacker, ESM::RefId::stringRefId("Health Damage"), 1.0f, 1.0f);
        }
    }

    void reduceWeaponCondition(float damage, bool hit, MWWorld::Ptr& weapon, const MWWorld::Ptr& attacker)
    {
        if (weapon.isEmpty())
            return;

        if (!hit)
            damage = 0.f;

        const bool weaphashealth = weapon.getClass().hasItemHealth(weapon);
        if (weaphashealth)
        {
            int weaphealth = weapon.getClass().getItemHealth(weapon);

            bool godmode
                = attacker == MWMechanics::getPlayer() && MWBase::Environment::get().getWorld()->getGodModeState();

            // weapon condition does not degrade when godmode is on
            if (!godmode)
            {
                const float fWeaponDamageMult = MWBase::Environment::get()
                                                    .getESMStore()
                                                    ->get<ESM::GameSetting>()
                                                    .find("fWeaponDamageMult")
                                                    ->mValue.getFloat();
                float x = std::max(1.f, fWeaponDamageMult * damage);

                weaphealth -= std::min(int(x), weaphealth);
                weapon.getCellRef().setCharge(weaphealth);
            }

            // Weapon broken? unequip it
            if (weaphealth == 0)
                weapon = *attacker.getClass().getInventoryStore(attacker).unequipItem(weapon);
        }
    }

    void adjustWeaponDamage(float& damage, const MWWorld::Ptr& weapon, const MWWorld::Ptr& attacker)
    {
        if (weapon.isEmpty())
            return;

        const bool weaphashealth = weapon.getClass().hasItemHealth(weapon);
        if (weaphashealth)
        {
            damage *= weapon.getClass().getItemNormalizedHealth(weapon);
        }

        static const float fDamageStrengthBase = MWBase::Environment::get()
                                                     .getESMStore()
                                                     ->get<ESM::GameSetting>()
                                                     .find("fDamageStrengthBase")
                                                     ->mValue.getFloat();
        static const float fDamageStrengthMult = MWBase::Environment::get()
                                                     .getESMStore()
                                                     ->get<ESM::GameSetting>()
                                                     .find("fDamageStrengthMult")
                                                     ->mValue.getFloat();
        damage *= fDamageStrengthBase
            + (attacker.getClass().getCreatureStats(attacker).getAttribute(ESM::Attribute::Strength).getModified()
                * fDamageStrengthMult * 0.1f);
    }

    void getHandToHandDamage(
        const MWWorld::Ptr& attacker, const MWWorld::Ptr& victim, float& damage, bool& healthdmg, float attackStrength)
    {
        const MWWorld::ESMStore& store = *MWBase::Environment::get().getESMStore();
        static const float minstrike = store.get<ESM::GameSetting>().find("fMinHandToHandMult")->mValue.getFloat();
        static const float maxstrike = store.get<ESM::GameSetting>().find("fMaxHandToHandMult")->mValue.getFloat();
        damage = static_cast<float>(attacker.getClass().getSkill(attacker, ESM::Skill::HandToHand));
        damage *= minstrike + ((maxstrike - minstrike) * attackStrength);

        MWMechanics::CreatureStats& otherstats = victim.getClass().getCreatureStats(victim);
        healthdmg = otherstats.isParalyzed() || otherstats.getKnockedDown();
        bool isWerewolf = (attacker.getClass().isNpc() && attacker.getClass().getNpcStats(attacker).isWerewolf());

        // Options in the launcher's combo box: unarmedFactorsStrengthComboBox
        // 0 = Do not factor strength into hand-to-hand combat.
        // 1 = Factor into werewolf hand-to-hand combat.
        // 2 = Ignore werewolves.
        const int factorStrength = Settings::game().mStrengthInfluencesHandToHand;
        if (factorStrength == 1 || (factorStrength == 2 && !isWerewolf))
        {
            damage
                *= attacker.getClass().getCreatureStats(attacker).getAttribute(ESM::Attribute::Strength).getModified()
                / 40.0f;
        }

        if (isWerewolf)
        {
            healthdmg = true;
            // GLOB instead of GMST because it gets updated during a quest
            damage *= MWBase::Environment::get().getWorld()->getGlobalFloat(MWWorld::Globals::sWerewolfClawMult);
        }
        if (healthdmg)
        {
            static const float fHandtoHandHealthPer
                = store.get<ESM::GameSetting>().find("fHandtoHandHealthPer")->mValue.getFloat();
            damage *= fHandtoHandHealthPer;
        }

        MWBase::SoundManager* sndMgr = MWBase::Environment::get().getSoundManager();
        auto& prng = MWBase::Environment::get().getWorld()->getPrng();
        if (isWerewolf)
        {
            const ESM::Sound* sound = store.get<ESM::Sound>().searchRandom("WolfHit", prng);
            if (sound)
                sndMgr->playSound3D(victim, sound->mId, 1.0f, 1.0f);
        }
        else if (!healthdmg)
        {
            static const std::array<ESM::RefId, 2> sounds
                = { ESM::RefId::stringRefId("Hand To Hand Hit"), ESM::RefId::stringRefId("Hand To Hand Hit 2") };
            sndMgr->playSound3D(victim, sounds[Misc::Rng::rollDice(sounds.size(), prng)], 1.0f, 1.0f);
        }
    }

    void applyFatigueLoss(const MWWorld::Ptr& attacker, const MWWorld::Ptr& weapon, float attackStrength, bool melee)
    {
        // somewhat of a guess, but using the weapon weight makes sense
        const MWWorld::Store<ESM::GameSetting>& store
            = MWBase::Environment::get().getESMStore()->get<ESM::GameSetting>();
        static const float vanillaFatigueAttackBase = store.find("fFatigueAttackBase")->mValue.getFloat();
        const float fFatigueAttackBase = Warband::movementValue(vanillaFatigueAttackBase, 1.5f);
        static const float fFatigueAttackMult = store.find("fFatigueAttackMult")->mValue.getFloat();
        static const float vanillaWeaponFatigueMult = store.find("fWeaponFatigueMult")->mValue.getFloat();
        const float fWeaponFatigueMult = Warband::movementValue(vanillaWeaponFatigueMult, 0.6f);
        CreatureStats& stats = attacker.getClass().getCreatureStats(attacker);
        MWMechanics::DynamicStat<float> fatigue = stats.getFatigue();
        const float normalizedEncumbrance = attacker.getClass().getNormalizedEncumbrance(attacker);

        bool godmode = attacker == MWMechanics::getPlayer() && MWBase::Environment::get().getWorld()->getGodModeState();
        const bool kinetic = attacker == MWMechanics::getPlayer() && Settings::game().mBrutalEnabled
            && brutalCombatStaminaEnabled();

        // Practice with the weapon in hand makes attacking with it less tiring.
        const float practised = !weapon.isEmpty() && weapon.getType() == ESM::Weapon::sRecordId
            ? Warband::skillFatigueScale(
                attacker.getClass().getSkill(attacker, weapon.getClass().getEquipmentSkill(weapon)))
            : 1.f;

        if (!godmode && kinetic && melee)
        {
            auto& stamina = stats.mBrutalStamina;
            const float weight = weapon.isEmpty() ? 0.f : weapon.getClass().getWeight(weapon);
            const float fraction = BrutalStamina::ordinarySwingFraction(stamina, weight,
                stats.mBrutalFastStrike, attackStrength,
                MWBase::Environment::get().getWorld()->getTimeManager()->getSimulationTime());
            stamina.mSwingCost = blockStaminaCost(fatigue, fraction) * practised
                * Warband::agilityFatigueScale(stats.getAttribute(ESM::Attribute::Agility).getModified());
            fatigue.setCurrent(std::max(0.f, fatigue.getCurrent() - stamina.mSwingCost));
            stats.setFatigue(fatigue);
            if (fatigue.getCurrent() <= 0.f)
                stamina.mExhausted = true;
        }
        else if (!godmode && !kinetic)
        {
            float fatigueLoss = fFatigueAttackBase + normalizedEncumbrance * fFatigueAttackMult;
            if (!weapon.isEmpty())
                fatigueLoss += weapon.getClass().getWeight(weapon) * attackStrength * fWeaponFatigueMult;
            fatigueLoss *= practised
                * Warband::agilityFatigueScale(stats.getAttribute(ESM::Attribute::Agility).getModified());
            fatigue.setCurrent(fatigue.getCurrent() - fatigueLoss);
            stats.setFatigue(fatigue);
        }
    }

    float getFightDistanceBias(const MWWorld::Ptr& actor1, const MWWorld::Ptr& actor2)
    {
        osg::Vec3f pos1(actor1.getRefData().getPosition().asVec3());
        osg::Vec3f pos2(actor2.getRefData().getPosition().asVec3());

        float d = getAggroDistance(actor1, pos1, pos2);

        static const int iFightDistanceBase = MWBase::Environment::get()
                                                  .getESMStore()
                                                  ->get<ESM::GameSetting>()
                                                  .find("iFightDistanceBase")
                                                  ->mValue.getInteger();
        static const float fFightDistanceMultiplier = MWBase::Environment::get()
                                                          .getESMStore()
                                                          ->get<ESM::GameSetting>()
                                                          .find("fFightDistanceMultiplier")
                                                          ->mValue.getFloat();

        return (iFightDistanceBase - fFightDistanceMultiplier * d);
    }

    float getAggroDistance(const MWWorld::Ptr& actor, const osg::Vec3f& lhs, const osg::Vec3f& rhs)
    {
        if (canActorMoveByZAxis(actor))
            return distanceIgnoreZ(lhs, rhs);
        return distance(lhs, rhs);
    }

    float getDistanceToBounds(const MWWorld::Ptr& actor, const MWWorld::Ptr& target)
    {
        osg::Vec3f actorPos(actor.getRefData().getPosition().asVec3());
        osg::Vec3f targetPos(target.getRefData().getPosition().asVec3());
        MWBase::World* world = MWBase::Environment::get().getWorld();

        float dist = (targetPos - actorPos).length();
        dist -= world->getHalfExtents(actor).y();
        dist -= world->getHalfExtents(target).y();
        return dist;
    }

    float getMeleeWeaponReach(const MWWorld::Ptr& actor, const MWWorld::Ptr& weapon)
    {
        MWBase::World* world = MWBase::Environment::get().getWorld();
        const MWWorld::Store<ESM::GameSetting>& store = world->getStore().get<ESM::GameSetting>();
        const float fCombatDistance = store.find("fCombatDistance")->mValue.getFloat();
        if (!weapon.isEmpty())
            return fCombatDistance * weapon.get<ESM::Weapon>()->mBase->mData.mReach;
        if (actor.getClass().isNpc())
            return fCombatDistance * store.find("fHandToHandReach")->mValue.getFloat();
        return fCombatDistance;
    }

    bool isInMeleeReach(const MWWorld::Ptr& actor, const MWWorld::Ptr& target, const float reach)
    {
        const float heightDiff = actor.getRefData().getPosition().pos[2] - target.getRefData().getPosition().pos[2];
        return std::abs(heightDiff) < reach && getDistanceToBounds(actor, target) < reach;
    }

    std::pair<osg::Vec3f, osg::Vec3f> getMeleeAim(const MWWorld::Ptr& actor)
    {
        auto world = MWBase::Environment::get().getWorld();
        const auto& position = actor.getRefData().getPosition();
        osg::Vec3f origin = position.asVec3()
            + osg::Vec3f(0,0,world->getHalfExtents(actor,true).z()*2.f*.85f);
        if (actor == getPlayer() && MWMechanics::brutalDmFirstPerson())
            if (const auto* animation = world->getAnimation(actor))
                if (const auto camera = animation->getBoneWorldMatrix("Camera"))
                    origin = camera->getTrans();
        const auto direction = osg::Quat(position.rot[2],osg::Vec3f(0,0,-1))
            * (osg::Quat(position.rot[0],osg::Vec3f(-1,0,0))*osg::Vec3f(0,1,0));
        return {origin,direction};
    }

    namespace
    {
        osg::Vec3f meleeTorsoPosition(const MWWorld::Ptr& target)
        {
            auto world = MWBase::Environment::get().getWorld();
            osg::Vec3f position = target.getRefData().getPosition().asVec3()
                + osg::Vec3f(0, 0, world->getHalfExtents(target, true).z() * 1.5f);
            const MWRender::Animation* animation = world->getAnimation(target);
            if (const auto* npc = dynamic_cast<const MWRender::NpcAnimation*>(animation))
                if (npc->getBodyAwarenessAnimation())
                    animation = npc->getBodyAwarenessAnimation();
            if (animation)
            {
                const auto spine = animation->getBoneWorldMatrix("Bip01 Spine1");
                const auto neck = animation->getBoneWorldMatrix("Bip01 Neck");
                if (spine && neck)
                    position = (spine->getTrans() + neck->getTrans()) * .5f;
            }
            return position;
        }
    }

    osg::Vec3f getMeleeTorsoPosition(const MWWorld::Ptr& actor)
    {
        return meleeTorsoPosition(actor);
    }

    bool hasReachableNpcGuardContact(const MWWorld::Ptr& actor, const MWWorld::Ptr& target, float reach,
        const osg::Vec3f& hitPosition, int contactPart)
    {
        if (!isAdaptiveGuardSurface(target, contactPart))
            return false;
        auto world = MWBase::Environment::get().getWorld();
        const osg::Vec3f origin = getMeleeAim(actor).first;
        const float length = reach + world->getHalfExtents(actor).y();
        const float distance = (hitPosition - origin).length();
        if (!std::isfinite(distance) || distance < .01f || distance > length + .05f)
            return false;
        const osg::Vec3f direction = (hitPosition - origin) / distance;
        const std::array<MWWorld::Ptr, 1> ignore{ actor };
        MWPhysics::RayCastingResult surface;
        if (!world->castRenderingRay(surface, origin, origin + direction * length,
                actor == getPlayer(), false, ignore, true)
            || surface.mHitObject != target || surface.mHitPart != contactPart)
            return false;
        const auto* animation = dynamic_cast<const MWRender::NpcAnimation*>(world->getAnimation(target));
        const auto contact = animation->traceNpcGuardMeshForCombat(origin, hitPosition);
        return contact && std::isfinite(contact->gap) && contact->gap <= sNpcGuardContactMargin
            && (contact->point - origin).length() <= length + .05f;
    }

    void refreshMeleeGuardContact(const MWWorld::Ptr& actor, MWWorld::Ptr& victim,
        osg::Vec3f& hitPosition, int& contactPart)
    {
        if (!Settings::game().mDarkMessiahNpcCombat || victim.isEmpty())
            return;
        contactPart = -1;
        auto world = MWBase::Environment::get().getWorld();
        const auto [origin, aimDirection] = getMeleeAim(actor);
        const osg::Vec3f toTorso = meleeTorsoPosition(victim) - origin;
        osg::Vec3f direction = actor == getPlayer() ? aimDirection : toTorso;
        if (direction.normalize() < .01f)
            return;
        MWWorld::Ptr weapon;
        if (actor.getClass().hasInventoryStore(actor))
        {
            auto& inventory = actor.getClass().getInventoryStore(actor);
            const auto slot = inventory.getSlot(actor.getClass().getCreatureStats(actor).mBrutalOffhandStrike
                    ? MWWorld::InventoryStore::Slot_CarriedLeft : MWWorld::InventoryStore::Slot_CarriedRight);
            if (slot != inventory.end() && slot->getType() == ESM::Weapon::sRecordId)
                weapon = *slot;
        }
        const float reach = getMeleeWeaponReach(actor, weapon);
        // Guard interception belongs in front of the selected body. An actor
        // further down the aim ray cannot cover a nearer vanilla target beside it.
        const float length = std::min(reach + world->getHalfExtents(actor).y(), toTorso * direction);
        if (length <= .01f)
            return;
        const std::array<MWWorld::Ptr, 1> ignore{ actor };
        MWPhysics::RayCastingResult surface;
        if (!world->castRenderingRay(surface, origin, origin + direction * length,
                actor == getPlayer(), false, ignore, true))
            return;
        if (surface.mHitObject == victim && isAdaptiveGuardSurface(victim, surface.mHitPart))
        {
            hitPosition = surface.mHitPos;
            contactPart = surface.mHitPart;
        }
        else if (!surface.mHitObject.isEmpty() && surface.mHitObject != victim
            && surface.mHitObject.getClass().isActor())
        {
            // Keep vanilla's chosen victim and its accuracy roll. Another actor
            // is cover, never a new recipient of the selected victim's hit.
            victim = {};
            hitPosition = {};
        }
    }

    namespace
    {
        // Half extents (degrees) of the visible view. A swing on screen crosses it
        // from edge to edge, so its contact area follows the current camera.
        struct SwingShape
        {
            float mYaw;
            float mPitch;
        };

        SwingShape getSwingShape()
        {
            const float pitch = std::clamp(Settings::camera().mFieldOfView.get(), 1.f, 179.f) * .5f;
            const float aspect = static_cast<float>(Settings::video().mResolutionX)
                / std::max(1, static_cast<int>(Settings::video().mResolutionY));
            const float yaw = osg::RadiansToDegrees(std::atan(std::tan(osg::DegreesToRadians(pitch)) * aspect));
            return { yaw, pitch };
        }

        // Rays end at the view edge: nothing off screen is struck. Skeleton points
        // lie inside the body, so the fallback area keeps a small margin.
        constexpr float sSwingRayMargin = 0.f;
        constexpr float sSwingAreaMargin = 6.f;

        // Cost of meeting a body at an offset (yaw right, pitch up; degrees). The
        // crosshair picks the target: nearest first, and leaving the stroke line
        // costs three times its travel, so a slash at head height meets the head
        // before a shoulder slightly below the line. Equal offsets go to the side
        // the blade reaches first: the imported Dark Messiah slash (bigslash_*_L,
        // impactdir actor-right) sweeps left to right; a chop falls from the top.
        float getSwingCost(std::string_view swing, float yaw, float pitch, bool reverseSlash = false)
        {
            constexpr float bladeTieBreak = .01f;
            const float slash = yaw * yaw + 9.f * pitch * pitch
                + ((reverseSlash ? yaw < 0.f : yaw > 0.f) ? bladeTieBreak : 0.f);
            const float chop = 9.f * yaw * yaw + pitch * pitch + (pitch < 0.f ? bladeTieBreak : 0.f);
            if (swing == "slash")
                return slash;
            if (swing == "chop")
                return chop;
            if (swing == "thrust")
                return yaw * yaw + pitch * pitch;
            return std::min(slash, chop);
        }

        // Symmetric 6-degree steps through zero, closed by the exact ends.
        std::vector<float> getSwingSteps(float low, float high)
        {
            std::vector<float> steps{ low, high };
            for (float step = 0.f; step < high; step += 6.f)
                steps.push_back(step);
            for (float step = -6.f; step > low; step -= 6.f)
                steps.push_back(step);
            return steps;
        }

        // Angular offsets swept from the aim for one player swing, nearest first.
        // A slash crosses the view, a chop falls through it and a thrust stays near
        // the point.
        std::vector<osg::Vec2f> getSwingFan(std::string_view swing, const SwingShape& shape, bool reverseSlash)
        {
            std::vector<osg::Vec2f> fan;
            const bool any = swing == "any";
            if (swing == "slash" || any)
                for (float yaw : getSwingSteps(-shape.mYaw - sSwingRayMargin, shape.mYaw + sSwingRayMargin))
                    for (float pitch : { -8.f, 0.f, 8.f })
                        fan.emplace_back(yaw, pitch);
            if (swing == "chop" || any)
                for (float pitch : getSwingSteps(-shape.mPitch - sSwingRayMargin, shape.mPitch + sSwingRayMargin))
                    for (float yaw : { -6.f, 0.f, 6.f })
                        fan.emplace_back(yaw, pitch);
            if (swing == "thrust")
                for (int yaw = -10; yaw <= 10; yaw += 5)
                    for (int pitch = -10; pitch <= 10; pitch += 5)
                        if (yaw * yaw + pitch * pitch <= 100)
                            fan.emplace_back(yaw, pitch);
            if (fan.empty())
                fan.emplace_back(0.f, 0.f);
            std::stable_sort(fan.begin(), fan.end(), [&](const osg::Vec2f& a, const osg::Vec2f& b) {
                return getSwingCost(swing, a.x(), a.y(), reverseSlash) < getSwingCost(swing, b.x(), b.y(), reverseSlash);
            });
            fan.erase(std::unique(fan.begin(), fan.end()), fan.end());
            return fan;
        }

        // The area a swing covers, with tolerance beyond its ray fan (degrees).
        bool isInSwingArea(std::string_view swing, const SwingShape& shape, float yaw, float pitch)
        {
            const bool slash = std::abs(yaw) <= shape.mYaw + sSwingAreaMargin && std::abs(pitch) <= 18.f;
            const bool chop = std::abs(yaw) <= 15.f && pitch >= -shape.mPitch - sSwingAreaMargin
                && pitch <= shape.mPitch + sSwingAreaMargin;
            if (swing == "slash")
                return slash;
            if (swing == "chop")
                return chop;
            if (swing == "thrust")
                return yaw * yaw + pitch * pitch <= 16.f * 16.f;
            return slash || chop;
        }
    }

    std::pair<MWWorld::Ptr, osg::Vec3f> getVanillaHitContact(const MWWorld::Ptr& actor, float reach)
    {
        // Lasciate ogne speranza, voi ch'entrate
        MWWorld::Ptr result;
        osg::Vec3f hitPos;
        float minDist = std::numeric_limits<float>::max();
        MWBase::World* world = MWBase::Environment::get().getWorld();
        const MWWorld::Store<ESM::GameSetting>& store = world->getStore().get<ESM::GameSetting>();

        // These GMSTs are not in degrees. They're tolerance angle sines multiplied by 90.
        // With the default values of 60, the actual tolerance angles are roughly 41.8 degrees.
        // Don't think too hard about it. In this place, thinking can cause permanent damage to your mental health.
        const float fCombatAngleXY = store.find("fCombatAngleXY")->mValue.getFloat() / 90.f;
        const float fCombatAngleZ = store.find("fCombatAngleZ")->mValue.getFloat() / 90.f;

        const ESM::Position& posdata = actor.getRefData().getPosition();
        const osg::Vec3f actorPos(posdata.asVec3());
        const osg::Vec3f actorDirXY = osg::Quat(posdata.rot[2], osg::Vec3(0, 0, -1)) * osg::Vec3f(0, 1, 0);
        // Only the player can look up, apparently.
        const float actorVerticalAngle = actor == getPlayer() ? -std::sin(posdata.rot[0]) : 0.f;
        const float actorEyeLevel = world->getHalfExtents(actor, true).z() * 2.f * 0.85f;
        const osg::Vec3f actorEyePos{ actorPos.x(), actorPos.y(), actorPos.z() + actorEyeLevel };
        const bool canMoveByZ = canActorMoveByZAxis(actor);

        // The player can target any active actor, non-playable actors only target their targets
        std::vector<MWWorld::Ptr> targets;
        if (actor != getPlayer())
            actor.getClass().getCreatureStats(actor).getAiSequence().getCombatTargets(targets);
        else
            MWBase::Environment::get().getMechanicsManager()->getActorsInRange(
                actorPos, static_cast<float>(Settings::game().mActorsProcessingRange), targets);

        for (MWWorld::Ptr& target : targets)
        {
            if (actor == target || target.getClass().getCreatureStats(target).isDead())
                continue;

            const float dist = getDistanceToBounds(actor, target);
            if (dist >= minDist || !isInMeleeReach(actor, target, reach))
                continue;

            const osg::Vec3f targetPos(target.getRefData().getPosition().asVec3());

            // Horizontal angle checks.
            osg::Vec2f actorToTargetXY{ targetPos.x() - actorPos.x(), targetPos.y() - actorPos.y() };
            actorToTargetXY.normalize();

            // Use dot product to check if the target is behind first...
            if (actorToTargetXY.x() * actorDirXY.x() + actorToTargetXY.y() * actorDirXY.y() <= 0.f)
                continue;

            // And then perp dot product to calculate the hit angle sine.
            // This gives us a horizontal hit range of [-asin(fCombatAngleXY / 90); asin(fCombatAngleXY / 90)]
            if (std::abs(actorToTargetXY.x() * actorDirXY.y() - actorToTargetXY.y() * actorDirXY.x()) > fCombatAngleXY)
                continue;

            // Vertical angle checks. Nice cliff racer hack, Todd.
            if (!canMoveByZ)
            {
                // The idea is that the body should always be possible to hit.
                // fCombatAngleZ is the tolerance for hitting the target's feet or head.
                osg::Vec3f actorToTargetFeet = targetPos - actorEyePos;
                osg::Vec3f actorToTargetHead = actorToTargetFeet;
                actorToTargetFeet.normalize();
                actorToTargetHead.z() += world->getHalfExtents(target, true).z() * 2.f;
                actorToTargetHead.normalize();

                if (actorVerticalAngle - actorToTargetHead.z() > fCombatAngleZ
                    || actorVerticalAngle - actorToTargetFeet.z() < -fCombatAngleZ)
                    continue;
            }

            // Gotta use physics somehow!
            if (!world->getLOS(actor, target))
                continue;

            minDist = dist;
            result = target;
        }

        // This hit position is currently used for spawning the blood effect.
        // Morrowind does this elsewhere, but roughly at the same time
        // and it would be hard to track the original hit results outside of this function
        // without code duplication
        // The idea is to use a random point on a plane in front of the target
        // that is defined by its width and height
        if (!result.isEmpty())
        {
            osg::Vec3f resultPos(result.getRefData().getPosition().asVec3());
            osg::Vec3f dirToActor = actorPos - resultPos;
            dirToActor.normalize();

            hitPos = resultPos + dirToActor * world->getHalfExtents(result).y();
            // -25% to 25% of width
            float xOffset = Misc::Rng::deviate(0.f, 0.25f, world->getPrng());
            // 20% to 100% of height
            float zOffset = Misc::Rng::deviate(0.6f, 0.4f, world->getPrng());
            hitPos.x() += world->getHalfExtents(result).x() * 2.f * xOffset;
            hitPos.z() += world->getHalfExtents(result).z() * 2.f * zOffset;
        }

        return std::make_pair(result, hitPos);
    }

    std::optional<BladeContact> traceWarbandBlade(const MWWorld::Ptr& actor, const osg::Vec3f& grip,
        const osg::Vec3f& tip, const osg::Vec3f& lastGrip, const osg::Vec3f& lastTip,
        const std::vector<MWWorld::Ptr>& struck)
    {
        MWBase::World* world = MWBase::Environment::get().getWorld();
        const osg::Vec3f actorPos = actor.getRefData().getPosition().asVec3();
        const float nearby = (tip - grip).length() + 300.f;

        // The player can strike anyone; an NPC only those it is fighting.
        std::vector<MWWorld::Ptr> targets;
        if (actor == getPlayer())
            MWBase::Environment::get().getMechanicsManager()->getActorsInRange(actorPos, nearby, targets);
        else
            actor.getClass().getCreatureStats(actor).getAiSequence().getCombatTargets(targets);
        std::erase_if(targets, [&](const MWWorld::Ptr& target) {
            return target == actor || target.getClass().getCreatureStats(target).isDead()
                || std::find(struck.begin(), struck.end(), target) != struck.end()
                || (target.getRefData().getPosition().asVec3() - actorPos).length() > nearby;
        });
        if (targets.empty())
            return std::nullopt;

        const osg::Vec3f eye = getMeleeAim(actor).first;
        constexpr int coverMask = MWPhysics::CollisionType_World | MWPhysics::CollisionType_Door
            | MWPhysics::CollisionType_HeightMap | MWPhysics::CollisionType_Dynamic;
        // Walls and objects only come between a weapon and its target with "Weapon recoil from
        // walls" on.
        const bool walls = Settings::game().mBrutalWallBounce;
        const auto uncovered = [&](const osg::Vec3f& point, const MWWorld::Ptr& target) {
            if (!walls)
                return true;
            const auto cover = world->getRayCasting()->castRay(eye, point, { target }, {}, coverMask);
            return !cover.mHit || (cover.mHitPos - eye).length() + .05f >= (point - eye).length();
        };
        const std::array<MWWorld::Ptr, 1> self{ actor };

        // The shields the targets carry, as their meshes stand this frame.
        std::vector<std::pair<MWWorld::Ptr, std::vector<std::array<osg::Vec3f, 3>>>> shields;
        for (const MWWorld::Ptr& target : targets)
        {
            const auto* animation = dynamic_cast<const MWRender::NpcAnimation*>(world->getAnimation(target));
            if (animation && hasSolidShield(target))
                shields.emplace_back(target, animation->getProjectileShieldTriangles());
        }

        const auto strikeBody = [&](const osg::Vec3f& from, const osg::Vec3f& to) -> std::optional<BladeContact> {
            for (const MWWorld::Ptr& target : targets)
            {
                if (target != getPlayer())
                    continue;
                // The player has no body to meet in first person: use an upright capsule, as wide
                // as a body however narrow the collision shape is.
                const osg::Vec3f base = target.getRefData().getPosition().asVec3();
                const osg::Vec3f half = world->getHalfExtents(target);
                const float radius = std::max(half.y() + 3.f, half.z() * 0.35f);
                for (int i = 0; i <= 8; ++i)
                {
                    const osg::Vec3f point = from + (to - from) * (i / 8.f);
                    const osg::Vec3f axis(base.x(), base.y(),
                        std::clamp(point.z(), base.z() + radius, base.z() + std::max(radius, 2.f * half.z() - radius)));
                    if ((point - axis).length() <= radius && uncovered(point, target))
                        return BladeContact{ target, point, -1 };
                }
            }
            // The mesh ray is costly: cast it only where the stroke comes near a target.
            const osg::Vec3f span = to - from;
            const bool close = std::any_of(targets.begin(), targets.end(), [&](const MWWorld::Ptr& target) {
                const osg::Vec3f half = world->getHalfExtents(target);
                const osg::Vec3f centre = target.getRefData().getPosition().asVec3() + osg::Vec3f(0, 0, half.z());
                const float along = span.length2() > 0.f
                    ? std::clamp((centre - from) * span / span.length2(), 0.f, 1.f) : 0.f;
                return (from + span * along - centre).length() <= std::max({ 100.f, 2.f * half.x(),
                    2.f * half.y(), 1.5f * half.z() });
            });
            if (!close)
                return std::nullopt;
            // Whatever else the ray meets first (scenery, a corpse, a bystander) is passed over.
            osg::Vec3f direction = span;
            if (direction.normalize() < 1e-3f)
                return std::nullopt;
            osg::Vec3f start = from;
            for (int pass = 0; pass < 6; ++pass)
            {
                MWPhysics::RayCastingResult ray;
                if (!world->castRenderingRay(ray, start, to, true, false, self, true))
                    break;
                if (!ray.mHitObject.isEmpty()
                    && std::find(targets.begin(), targets.end(), ray.mHitObject) != targets.end())
                {
                    if (uncovered(ray.mHitPos, ray.mHitObject))
                        return BladeContact{ ray.mHitObject, ray.mHitPos, ray.mHitPart };
                    break;
                }
                start = ray.mHitPos + direction * 2.f;
                if ((to - start) * direction <= 0.f)
                    break;
            }
            return std::nullopt;
        };
        // A shield counts when the weapon reaches it before anyone's body.
        const auto strike = [&](const osg::Vec3f& from, const osg::Vec3f& to) -> std::optional<BladeContact> {
            float nearest = 2.f;
            MWWorld::Ptr holder;
            for (const auto& [target, triangles] : shields)
                for (const auto& triangle : triangles)
                    if (const auto fraction = MWRender::NpcGuardIk::segmentTriangleHit(from, to, triangle);
                        fraction && *fraction < nearest)
                    {
                        nearest = *fraction;
                        holder = target;
                    }
            if (holder.isEmpty())
                return strikeBody(from, to);
            const osg::Vec3f point = from + (to - from) * nearest;
            if (auto body = strikeBody(from, point))
                return body;
            if (!uncovered(point, holder))
                return std::nullopt;
            return BladeContact{ holder, point, ESM::PRT_Shield };
        };

        // Fill in between frames, so that a fast swing cannot pass through anyone: the weapon
        // turns from where it was to where it is, its end following an arc.
        const float travel = std::max((tip - lastTip).length(), (grip - lastGrip).length());
        const int steps = std::clamp(static_cast<int>(std::ceil(travel / 15.f)), 1, 12);
        const osg::Vec3f lastBlade = lastTip - lastGrip;
        const osg::Vec3f blade = tip - grip;
        osg::Quat turn;
        turn.makeRotate(lastBlade, blade);
        const osg::Vec3f forward
            = osg::Quat(actor.getRefData().getPosition().rot[2], osg::Vec3f(0, 0, -1)) * osg::Vec3f(0, 1, 0);
        osg::Vec3f fromGrip = lastGrip;
        osg::Vec3f fromTip = lastTip;
        for (int step = 1; step <= steps; ++step)
        {
            const float share = static_cast<float>(step) / steps;
            const osg::Vec3f toGrip = lastGrip + (grip - lastGrip) * share;
            osg::Quat part;
            part.slerp(share, osg::Quat(), turn);
            osg::Vec3f direction = part * lastBlade;
            direction.normalize();
            const osg::Vec3f toTip
                = toGrip + direction * (lastBlade.length() + (blade.length() - lastBlade.length()) * share);
            // Along the weapon from the hand, then the paths its length took.
            if (auto contact = strike(toGrip, toTip))
                return contact;
            for (const float along : { 0.25f, 0.5f, 0.75f, 1.f })
                if (auto contact = strike(fromGrip + (fromTip - fromGrip) * along, toGrip + (toTip - toGrip) * along))
                    return contact;
            // Someone standing inside the reach of the arm is struck by it.
            if ((toGrip - actorPos) * forward > 0.f)
                if (auto contact = strike(osg::Vec3f(actorPos.x(), actorPos.y(), toGrip.z()), toGrip))
                    return contact;
            fromGrip = toGrip;
            fromTip = toTip;
        }
        return std::nullopt;
    }

    std::pair<MWWorld::Ptr, osg::Vec3f> getHitContact(
        const MWWorld::Ptr& actor, float reach, int* contactPart, std::string_view swing,
        std::vector<MeleeFollowThrough>* followThrough)
    {
        if(contactPart)*contactPart=-1;
        // The swing's own weapon has already found what it struck.
        const CreatureStats& attackerStats = actor.getClass().getCreatureStats(actor);
        if (attackerStats.mWarbandBladeResolving)
        {
            if (contactPart)
                *contactPart = attackerStats.mWarbandBladePart;
            return { attackerStats.mWarbandBladeTarget, attackerStats.mWarbandBladePoint };
        }
        if (!Settings::game().mBrutalMeleeGeometry)
        {
            return getVanillaHitContact(actor, reach);
        }
        // Lasciate ogne speranza, voi ch'entrate
        MWWorld::Ptr result;
        osg::Vec3f hitPos;
        float minDist = std::numeric_limits<float>::max();
        MWBase::World* world = MWBase::Environment::get().getWorld();
        const MWWorld::Store<ESM::GameSetting>& store = world->getStore().get<ESM::GameSetting>();

        const auto [aimOrigin,aimDirection] = getMeleeAim(actor);
        constexpr int coverMask = MWPhysics::CollisionType_World | MWPhysics::CollisionType_Door
            | MWPhysics::CollisionType_HeightMap | MWPhysics::CollisionType_Dynamic;
        const auto clearContact = [&](const osg::Vec3f& point, const MWWorld::Ptr& target) {
            // A victim's own physical limb hulls may lie outside its rendered
            // skin. Ignore that victim, while retaining intervening cover.
            const auto cover = world->getRayCasting()->castRay(aimOrigin,point,{target},{},coverMask);
            return !cover.mHit || (cover.mHitPos-aimOrigin).length()+.05f >= (point-aimOrigin).length();
        };
        if (Settings::game().mBrutalMeleeGeometry && actor == getPlayer())
        {
            // Vanilla reach is measured from actor bounds, not its center.
            // Retain that allowance while requiring a real surface on the stroke.
            const float length = reach+world->getHalfExtents(actor).y();
            const SwingShape shape = getSwingShape();
            const bool reverseSlash = actor.getClass().getCreatureStats(actor).mBrutalSlashRight;
            std::vector<osg::Vec2f> fan{ osg::Vec2f() };
            std::vector<MWWorld::Ptr> candidates;
            bool guardInRange = false;
            if (!swing.empty())
            {
                // Air swings cast nothing: a fan only runs with a living actor in reach.
                std::vector<MWWorld::Ptr> nearby;
                MWBase::Environment::get().getMechanicsManager()->getActorsInRange(
                    actor.getRefData().getPosition().asVec3(), length * 2.f, nearby);
                for (const MWWorld::Ptr& other : nearby)
                    if (other != actor && !other.getClass().getCreatureStats(other).isDead())
                    {
                        if (isInMeleeReach(actor, other, reach))
                            candidates.push_back(other);
                        guardInRange = guardInRange || hasAdaptiveGuardMesh(other);
                    }
                if (candidates.empty() && !guardInRange)
                    return {};
                if (candidates.size() < 2 && !guardInRange)
                    followThrough = nullptr;
                fan = getSwingFan(swing, shape, reverseSlash);
            }
            osg::Vec3f right = aimDirection ^ osg::Vec3f(0, 0, 1);
            if (right.normalize() < 1e-3f)
                right = osg::Quat(actor.getRefData().getPosition().rot[2], osg::Vec3f(0, 0, -1)) * osg::Vec3f(1, 0, 0);
            const osg::Vec3f up = right ^ aimDirection;
            struct BodyPoint { std::string_view bone; int part; };
            static constexpr std::array<BodyPoint, 13> bodyPoints{ {
                { "Bip01 Head", ESM::PRT_Head }, { "Bip01 Neck", ESM::PRT_Neck },
                { "Bip01 Spine2", ESM::PRT_Cuirass }, { "Bip01 Spine1", ESM::PRT_Cuirass },
                { "Bip01 Pelvis", ESM::PRT_Groin }, { "Bip01 L UpperArm", ESM::PRT_LUpperarm },
                { "Bip01 R UpperArm", ESM::PRT_RUpperarm }, { "Bip01 L Forearm", ESM::PRT_LForearm },
                { "Bip01 R Forearm", ESM::PRT_RForearm }, { "Bip01 L Thigh", ESM::PRT_LLeg },
                { "Bip01 R Thigh", ESM::PRT_RLeg }, { "Bip01 L Calf", ESM::PRT_LKnee },
                { "Bip01 R Calf", ESM::PRT_RKnee } } };
            constexpr float bodyRadius = 20.f;
            if (actor.getClass().getCreatureStats(actor).mBrutalSlideAttack && swing == "slash")
            {
                // Folded limbs can fall between the regular six-degree rays.
                // Their current bones add samples inside the same visible stroke;
                // only a rendered surface hit below can authenticate the contact.
                for (const MWWorld::Ptr& target : candidates)
                {
                    const MWRender::Animation* animation = world->getAnimation(target);
                    if (const auto* npc = dynamic_cast<const MWRender::NpcAnimation*>(animation))
                        if (npc->getBodyAwarenessAnimation())
                            animation = npc->getBodyAwarenessAnimation();
                    if (!animation)
                        continue;
                    for (const BodyPoint& body : bodyPoints)
                    {
                        const auto bone = animation->getBoneWorldMatrix(body.bone);
                        if (!bone)
                            continue;
                        const osg::Vec3f offset = bone->getTrans() - aimOrigin;
                        const float forward = offset * aimDirection;
                        if (!(forward > 0.f) || offset.length() > length + bodyRadius)
                            continue;
                        const float yaw = osg::RadiansToDegrees(std::atan2(offset * right, forward));
                        const float pitch = osg::RadiansToDegrees(
                            std::atan2(offset * up, std::hypot(forward, offset * right)));
                        if (std::isfinite(yaw) && std::isfinite(pitch) && std::abs(yaw) <= shape.mYaw
                            && std::abs(pitch) <= std::min(8.f, shape.mPitch))
                            fan.emplace_back(yaw, pitch);
                    }
                }
                std::stable_sort(fan.begin(), fan.end(), [&](const osg::Vec2f& a, const osg::Vec2f& b) {
                    return getSwingCost(swing, a.x(), a.y(), reverseSlash)
                        < getSwingCost(swing, b.x(), b.y(), reverseSlash);
                });
                fan.erase(std::unique(fan.begin(), fan.end()), fan.end());
            }
            std::pair<MWWorld::Ptr, osg::Vec3f> firstContact;
            for (const osg::Vec2f& offset : fan)
            {
                const float yaw = osg::DegreesToRadians(offset.x()), pitch = osg::DegreesToRadians(offset.y());
                const osg::Vec3f direction = aimDirection * (std::cos(pitch) * std::cos(yaw))
                    + right * (std::cos(pitch) * std::sin(yaw)) + up * std::sin(pitch);
                MWPhysics::RayCastingResult contact;
                if (world->castRenderingRay(contact,aimOrigin,aimOrigin+direction*length,true,false,{},true)
                    && !contact.mHitObject.isEmpty() && contact.mHitObject.getClass().isActor()
                    && !contact.mHitObject.getClass().getCreatureStats(contact.mHitObject).isDead()
                    && (isInMeleeReach(actor,contact.mHitObject,reach)
                        || isAdaptiveGuardSurface(contact.mHitObject, contact.mHitPart))
                    && clearContact(contact.mHitPos,contact.mHitObject))
                {
                    if (firstContact.first.isEmpty())
                    {
                        if (contactPart)
                            *contactPart = contact.mHitPart;
                        firstContact = { contact.mHitObject, contact.mHitPos };
                        if (!followThrough)
                            return firstContact;
                    }
                    else if (contact.mHitObject != firstContact.first
                        && std::none_of(followThrough->begin(), followThrough->end(), [&](const MeleeFollowThrough& hit) {
                               return hit.mTarget == contact.mHitObject;
                           }))
                        followThrough->push_back({ contact.mHitObject, contact.mHitPos, contact.mHitPart });
                }
            }
            if (!firstContact.first.isEmpty())
                return firstContact;
            // No ray touched a surface: accept a body whose skeleton lies inside the
            // swing area. The point nearest the stroke is the contact.
            MWWorld::Ptr best;
            osg::Vec3f bestPoint;
            int bestPart = -1;
            float bestAngle = std::numeric_limits<float>::max();
            const auto consider = [&](const MWWorld::Ptr& target, const osg::Vec3f& point, int part) {
                const osg::Vec3f offset = point - aimOrigin;
                const float forward = offset * aimDirection;
                if (forward <= 0.f || offset.length() > length + bodyRadius)
                    return;
                const float yaw = osg::RadiansToDegrees(std::atan2(offset * right, forward));
                const float pitch = osg::RadiansToDegrees(
                    std::atan2(offset * up, std::hypot(forward, offset * right)));
                const float angle = getSwingCost(swing, yaw, pitch, reverseSlash);
                if (angle < bestAngle && isInSwingArea(swing, shape, yaw, pitch) && clearContact(point,target))
                {
                    best = target;
                    bestPoint = point;
                    bestPart = part;
                    bestAngle = angle;
                }
            };
            for (const MWWorld::Ptr& target : candidates)
            {
                if (!world->getLOS(actor, target))
                    continue;
                const MWRender::Animation* animation = world->getAnimation(target);
                if (const auto* npc = dynamic_cast<const MWRender::NpcAnimation*>(animation))
                    if (npc->getBodyAwarenessAnimation())
                        animation = npc->getBodyAwarenessAnimation();
                bool skeleton = false;
                if (animation)
                {
                    for (const BodyPoint& body : bodyPoints)
                        if (const auto bone = animation->getBoneWorldMatrix(body.bone))
                        {
                            consider(target, bone->getTrans(), body.part);
                            skeleton = true;
                        }
                    // The head bone sits at the skull base; the skull centre lies above it.
                    const auto head = animation->getBoneWorldMatrix("Bip01 Head");
                    const auto neck = animation->getBoneWorldMatrix("Bip01 Neck");
                    if (head && neck)
                        consider(target, head->getTrans() + (head->getTrans() - neck->getTrans()) * .6f, ESM::PRT_Head);
                }
                if (!skeleton)
                    consider(target, target.getRefData().getPosition().asVec3()
                        + osg::Vec3f(0, 0, world->getHalfExtents(target, true).z()), -1);
            }
            if (!best.isEmpty())
            {
                MWPhysics::RayCastingResult barrier;
                if (world->castRenderingRay(barrier, aimOrigin, bestPoint, true, false, {}, true)
                    && isAdaptiveGuardSurface(barrier.mHitObject, barrier.mHitPart)
                    && clearContact(barrier.mHitPos, barrier.mHitObject))
                {
                    if (contactPart)
                        *contactPart = barrier.mHitPart;
                    return { barrier.mHitObject, barrier.mHitPos };
                }
                if(contactPart)*contactPart=bestPart;
                return {best,bestPoint};
            }
            return {};
        }

        // These GMSTs are not in degrees. They're tolerance angle sines multiplied by 90.
        // With the default values of 60, the actual tolerance angles are roughly 41.8 degrees.
        // Don't think too hard about it. In this place, thinking can cause permanent damage to your mental health.
        const float fCombatAngleXY = store.find("fCombatAngleXY")->mValue.getFloat() / 90.f;
        const float fCombatAngleZ = store.find("fCombatAngleZ")->mValue.getFloat() / 90.f;

        const ESM::Position& posdata = actor.getRefData().getPosition();
        const osg::Vec3f actorPos(posdata.asVec3());
        const osg::Vec3f actorDirXY = osg::Quat(posdata.rot[2], osg::Vec3(0, 0, -1)) * osg::Vec3f(0, 1, 0);
        // Only the player can look up, apparently.
        const float actorVerticalAngle = actor == getPlayer() ? -std::sin(posdata.rot[0]) : 0.f;
        const float actorEyeLevel = world->getHalfExtents(actor, true).z() * 2.f * 0.85f;
        const osg::Vec3f actorEyePos{ actorPos.x(), actorPos.y(), actorPos.z() + actorEyeLevel };
        const bool canMoveByZ = canActorMoveByZAxis(actor);

        // The player can target any active actor, non-playable actors only target their targets
        std::vector<MWWorld::Ptr> targets;
        if (actor != getPlayer())
            actor.getClass().getCreatureStats(actor).getAiSequence().getCombatTargets(targets);
        else
            MWBase::Environment::get().getMechanicsManager()->getActorsInRange(
                actorPos, static_cast<float>(Settings::game().mActorsProcessingRange), targets);

        for (MWWorld::Ptr& target : targets)
        {
            if (actor == target || target.getClass().getCreatureStats(target).isDead())
                continue;

            const float dist = getDistanceToBounds(actor, target);
            if (dist >= minDist || !isInMeleeReach(actor, target, reach))
                continue;

            const osg::Vec3f targetPos(target.getRefData().getPosition().asVec3());

            // Horizontal angle checks.
            osg::Vec2f actorToTargetXY{ targetPos.x() - actorPos.x(), targetPos.y() - actorPos.y() };
            actorToTargetXY.normalize();

            // Use dot product to check if the target is behind first...
            if (actorToTargetXY.x() * actorDirXY.x() + actorToTargetXY.y() * actorDirXY.y() <= 0.f)
                continue;

            // And then perp dot product to calculate the hit angle sine.
            // This gives us a horizontal hit range of [-asin(fCombatAngleXY / 90); asin(fCombatAngleXY / 90)]
            if (std::abs(actorToTargetXY.x() * actorDirXY.y() - actorToTargetXY.y() * actorDirXY.x()) > fCombatAngleXY)
                continue;

            // Vertical angle checks. Nice cliff racer hack, Todd.
            if (!canMoveByZ)
            {
                // The idea is that the body should always be possible to hit.
                // fCombatAngleZ is the tolerance for hitting the target's feet or head.
                osg::Vec3f actorToTargetFeet = targetPos - actorEyePos;
                osg::Vec3f actorToTargetHead = actorToTargetFeet;
                actorToTargetFeet.normalize();
                actorToTargetHead.z() += world->getHalfExtents(target, true).z() * 2.f;
                actorToTargetHead.normalize();

                if (actorVerticalAngle - actorToTargetHead.z() > fCombatAngleZ
                    || actorVerticalAngle - actorToTargetFeet.z() < -fCombatAngleZ)
                    continue;
            }

            // Gotta use physics somehow!
            if (!world->getLOS(actor, target))
                continue;

            minDist = dist;
            result = target;
        }

        if (!result.isEmpty())
        {
            // AI still chooses its combat target by the existing rules, then
            // resolves a deterministic aimed torso contact instead of a random
            // blood position. The actual current mesh can intercept with a shield.
            const osg::Vec3f target = meleeTorsoPosition(result);
            osg::Vec3f direction=target-aimOrigin;
            const float distance=direction.normalize();
            if(distance<.01f)return {};
            const osg::Vec3f end=target+direction*(world->getHalfExtents(result).y()+16.f);
            const std::array<MWWorld::Ptr,1> ignore{actor};
            MWPhysics::RayCastingResult contact;
            const bool rendered=world->castRenderingRay(contact,aimOrigin,end,false,false,ignore,true);
            if(rendered && contact.mHitObject==result && clearContact(contact.mHitPos,result))
            {
                if(contactPart)*contactPart=contact.mHitPart;
                return {result,contact.mHitPos};
            }
            if(result==getPlayer())
            {
                // The FP torso is intentionally hidden. Its physical body still
                // receives AI blows; a visible shield above was tested first,
                // without the broader character capsule hiding its real surface.
                const auto body=world->getRayCasting()->castRay(aimOrigin,end,{actor},{result},MWPhysics::CollisionType_Actor);
                if(body.mHit && body.mHitObject==result && clearContact(body.mHitPos,result)
                    && (!rendered || (contact.mHitPos-aimOrigin).length()+.05f>=(body.mHitPos-aimOrigin).length()))
                {
                    if(contactPart)*contactPart=ESM::PRT_Cuirass;
                    return {result,body.mHitPos};
                }
            }
            return {};
        }

        return std::make_pair(result, hitPos);
    }

    bool friendlyHit(const MWWorld::Ptr& attacker, const MWWorld::Ptr& target, bool complain)
    {
        const MWWorld::Ptr& player = getPlayer();
        if (attacker != player)
            return false;

        std::set<MWWorld::Ptr> followersAttacker;
        MWBase::Environment::get().getMechanicsManager()->getActorsSidingWith(attacker, followersAttacker);
        if (followersAttacker.find(target) == followersAttacker.end())
            return false;

        MWMechanics::CreatureStats& statsTarget = target.getClass().getCreatureStats(target);
        if (statsTarget.getAiSequence().isInCombat())
            return true;
        statsTarget.friendlyHit();
        if (statsTarget.getFriendlyHits() >= 4)
            return false;

        if (complain)
            MWBase::Environment::get().getDialogueManager()->say(target, ESM::RefId::stringRefId("hit"));
        return true;
    }

}
