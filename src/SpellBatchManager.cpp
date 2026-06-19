#include "SpellBatchManager.h"
#include "Config.h"
#include "GameTime.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "SpellAuras.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "Unit.h"
#include <algorithm>

namespace
{
SpellBatchManager spellBatchManager;
}

SpellBatchManager* sSpellBatchMgr = &spellBatchManager;

// ---------------------------------------------------------------------------
// Config
// ---------------------------------------------------------------------------

void SpellBatchManager::LoadConfig(bool reload)
{
    _enabled = sConfigMgr->GetOption<bool>("SpellBatch.Enable", false);
    _windowMs = std::max<uint32>(1, sConfigMgr->GetOption<uint32>("SpellBatch.Window", 400));
    _dedup = sConfigMgr->GetOption<bool>("SpellBatch.Dedup", true);
    _maxQueuePerPlayer = std::max<uint32>(1, sConfigMgr->GetOption<uint32>("SpellBatch.MaxQueuePerPlayer", 5));
    _debug = sConfigMgr->GetOption<bool>("SpellBatch.Debug", false);
    _maxExpiryMs = _windowMs * 2;

    if (!_enabled)
    {
        _playerQueues.clear();
        _castQueue.clear();
        _deferredChargeDrops.clear();
        _accumulator = 0;
        _stats = SpellBatchStats{};
    }

    LOG_INFO("server.loading", "SpellBatch: {} window={}ms maxQueue={} dedup={} debug={} reload={}",
        _enabled ? "enabled" : "disabled", _windowMs, _maxQueuePerPlayer, _dedup, _debug, reload);
}

// ---------------------------------------------------------------------------
// ShouldBatch / ShouldBatchCast
// ---------------------------------------------------------------------------

bool SpellBatchManager::ShouldBatch(Unit* caster, SpellInfo const* spellInfo, TriggerCastFlags triggerFlags) const
{
    if (!_enabled || _processing || !caster || !spellInfo)
        return false;

    if (!caster->IsPlayer())
        return false;

    if (triggerFlags != TRIGGERED_NONE)
        return false;

    if (spellInfo->IsPassive() || spellInfo->IsAutoRepeatRangedSpell() || spellInfo->IsChanneled())
        return false;

    // "On next swing" spells (Heroic Strike, Cleave, Maul) bind to the melee
    // autoattack timer rather than a cast bar — batching them would delay a
    // melee swing by up to the full window, which is undesirable.
    if (spellInfo->HasAttribute(SPELL_ATTR0_ON_NEXT_SWING_NO_DAMAGE) ||
        spellInfo->HasAttribute(SPELL_ATTR0_ON_NEXT_SWING))
        return false;

    // Vehicle-originated spells: the opcode handler may re-route mover to the
    // player, making them pass IsPlayer() even though they are vehicle abilities.
    if (spellInfo->HasAttribute(SPELL_ATTR6_ORIGINATE_FROM_CONTROLLER))
        return false;

    return true;
}

bool SpellBatchManager::ShouldBatchCast(Unit* caster, SpellInfo const* spellInfo, TriggerCastFlags flags) const
{
    if (!_enabled || _processing || !caster || !spellInfo)
        return false;

    if (!caster->IsPlayer())
        return false;

    if (flags != TRIGGERED_NONE)
        return false;

    if (spellInfo->IsPassive() || spellInfo->IsAutoRepeatRangedSpell() || spellInfo->IsChanneled())
        return false;

    return true;
}

// ---------------------------------------------------------------------------
// Prepare queue (opcode handler path)
// ---------------------------------------------------------------------------

uint32 SpellBatchManager::GetTotalQueueSize() const
{
    uint32 total = 0;
    for (auto const& [guid, queue] : _playerQueues)
        total += static_cast<uint32>(queue.size());
    return total;
}

bool SpellBatchManager::QueueSpell(QueuedSpell const& queued)
{
    PlayerQueue& queue = _playerQueues[queued.casterGuid];

    if (_dedup)
    {
        for (QueuedSpell& existing : queue)
        {
            if (existing.spellId == queued.spellId)
            {
                existing = queued;
                ++_stats.totalDeduplicated;

                if (_debug)
                    LOG_INFO("server.loading", "SpellBatch: dedup spell={} caster={}",
                        queued.spellId, queued.casterGuid.ToString());

                return true;
            }
        }
    }

    if (static_cast<uint32>(queue.size()) >= _maxQueuePerPlayer)
    {
        ++_stats.totalDropped;

        if (_debug)
            LOG_INFO("server.loading", "SpellBatch: queue full, dropping spell={} caster={} (limit={})",
                queued.spellId, queued.casterGuid.ToString(), _maxQueuePerPlayer);

        return false;
    }

    queue.push_back(queued);
    ++_stats.totalQueued;

    if (_debug)
        LOG_INFO("server.loading", "SpellBatch: queued spell={} caster={} queueSize={}",
            queued.spellId, queued.casterGuid.ToString(), queue.size());

    return true;
}

bool SpellBatchManager::CancelQueuedSpell(ObjectGuid const& casterGuid, uint32 spellId)
{
    auto it = _playerQueues.find(casterGuid);
    if (it == _playerQueues.end())
        return false;

    PlayerQueue& queue = it->second;
    auto pos = std::find_if(queue.begin(), queue.end(),
        [spellId](QueuedSpell const& q) { return q.spellId == spellId; });

    if (pos == queue.end())
        return false;

    queue.erase(pos);

    if (queue.empty())
        _playerQueues.erase(it);

    if (_debug)
        LOG_INFO("server.loading", "SpellBatch: cancelled spell={} caster={}", spellId, casterGuid.ToString());

    return true;
}

void SpellBatchManager::ClearPlayerQueue(ObjectGuid const& casterGuid)
{
    _playerQueues.erase(casterGuid);
}

// ---------------------------------------------------------------------------
// Cast queue (effect-application path)
// ---------------------------------------------------------------------------

void SpellBatchManager::QueueCast(Spell* spell, bool skipCheck)
{
    // update() fires every server tick while m_timer == 0 — guard against
    // the same Spell* being enqueued multiple times before the batch fires.
    for (QueuedCast const& qc : _castQueue)
        if (qc.spell == spell)
            return;

    _castQueue.push_back({spell, skipCheck});
    ++_stats.totalCastQueued;

    if (_debug)
        LOG_INFO("server.loading", "SpellBatch: cast-effect deferred spell={}",
            spell->GetSpellInfo()->Id);
}

void SpellBatchManager::RemoveFromCastQueue(Spell* spell)
{
    // Null out the entry rather than erasing, so iterators in ProcessBatch remain valid.
    for (QueuedCast& qc : _castQueue)
        if (qc.spell == spell)
            qc.spell = nullptr;
}

bool SpellBatchManager::IsInCastQueue(Spell const* spell) const
{
    for (QueuedCast const& qc : _castQueue)
        if (qc.spell == spell)
            return true;
    return false;
}

void SpellBatchManager::DeferChargeDrop(Aura* ownerAura)
{
    // Use a set so the same aura is only dropped once even if multiple spells
    // in the batch consumed it (e.g. both Holy Light and Holy Shock using the
    // same Divine Favor charge — the aura has 1 charge, drop it once).
    _deferredChargeDrops.insert(ownerAura);
}

// ---------------------------------------------------------------------------
// Update — fixed-interval tick
// ---------------------------------------------------------------------------

void SpellBatchManager::Update(uint32 diff)
{
    if (!_enabled)
        return;

    // Accumulator always advances so the tick is a fixed server clock,
    // not a rolling window that only runs when spells are queued.
    _accumulator += diff;
    if (_accumulator < _windowMs)
        return;

    // Keep the remainder for accurate next-tick timing (handles large diffs cleanly).
    _accumulator %= _windowMs;

    if (!_playerQueues.empty() || !_castQueue.empty())
        ProcessBatch();
}

// ---------------------------------------------------------------------------
// Validate / Execute (prepare queue)
// ---------------------------------------------------------------------------

BatchedSpellValidation SpellBatchManager::Validate(QueuedSpell const& queued) const
{
    BatchedSpellValidation validation;
    validation.queued = queued;
    validation.spellInfo = sSpellMgr->GetSpellInfo(queued.spellId);

    Player* player = ObjectAccessor::FindPlayer(queued.casterGuid);
    if (!player || !validation.spellInfo)
    {
        validation.result = SPELL_FAILED_BAD_TARGETS;
        return validation;
    }

    Unit* caster = player;
    if (queued.moverGuid && queued.moverGuid != player->GetGUID())
        if (Unit* mover = ObjectAccessor::GetUnit(*player, queued.moverGuid))
            caster = mover;

    SpellCastTargets targets = queued.targets;
    targets.Update(caster);

    Spell spell(caster, validation.spellInfo, queued.triggerFlags);
    spell.m_cast_count = queued.castCount;
    spell.InitExplicitTargets(targets);
    spell.LoadScripts();
    validation.result = spell.CheckCast(true);

    return validation;
}

void SpellBatchManager::ExecutePrepared(BatchedSpellValidation const& validation) const
{
    Player* player = ObjectAccessor::FindPlayer(validation.queued.casterGuid);
    if (!player || !validation.spellInfo)
        return;

    Unit* caster = player;
    if (validation.queued.moverGuid && validation.queued.moverGuid != player->GetGUID())
        if (Unit* mover = ObjectAccessor::GetUnit(*player, validation.queued.moverGuid))
            caster = mover;

    if (validation.result != SPELL_CAST_OK)
    {
        Spell::SendCastResult(player, validation.spellInfo, validation.queued.castCount, validation.result);
        return;
    }

    SpellCastTargets targets = validation.queued.targets;
    targets.Update(caster);

    // skipInitialCheck = true: CheckCast was already done in the validate phase so we
    // skip it here to prevent a previous spell in the same batch from invalidating the next.
    Spell* spell = new Spell(caster, validation.spellInfo, validation.queued.triggerFlags, ObjectGuid::Empty, true);
    spell->m_cast_count = validation.queued.castCount;
    spell->prepare(&targets, nullptr, true);
}

// ---------------------------------------------------------------------------
// ProcessBatch — two-phase prepare queue + cast queue
// ---------------------------------------------------------------------------

void SpellBatchManager::ProcessBatch()
{
    if ((_playerQueues.empty() && _castQueue.empty()) || _processing)
        return;

    _processing = true;
    ++_stats.batchCount;

    uint64 const now = GameTime::GetGameTimeMS().count();

    // -----------------------------------------------------------------------
    // Phase 1 & 2: prepare queue (instant spells from opcode handler)
    //   Phase 1 — validate all against current world state
    //   Phase 2 — execute valid spells (skipInitialCheck so the batch is atomic)
    // -----------------------------------------------------------------------
    if (!_playerQueues.empty())
    {
        size_t totalSize = 0;
        for (auto const& [guid, queue] : _playerQueues)
            totalSize += queue.size();

        std::vector<QueuedSpell> prepBatch;
        prepBatch.reserve(totalSize);

        for (auto& [guid, queue] : _playerQueues)
        {
            for (QueuedSpell& queued : queue)
            {
                if (now > queued.queuedAtMs && (now - queued.queuedAtMs) > _maxExpiryMs)
                {
                    ++_stats.totalExpired;

                    if (_debug)
                        LOG_INFO("server.loading", "SpellBatch: expired spell={} caster={} age={}ms",
                            queued.spellId, guid.ToString(), now - queued.queuedAtMs);
                    continue;
                }

                prepBatch.push_back(std::move(queued));
            }
        }

        _playerQueues.clear();

        std::stable_sort(prepBatch.begin(), prepBatch.end(),
            [](QueuedSpell const& a, QueuedSpell const& b) { return a.queuedAtMs < b.queuedAtMs; });

        std::vector<BatchedSpellValidation> validations;
        validations.reserve(prepBatch.size());
        for (QueuedSpell const& q : prepBatch)
            validations.push_back(Validate(q));

        uint32 executed = 0;
        uint32 rejected = 0;
        for (BatchedSpellValidation const& v : validations)
        {
            ExecutePrepared(v);
            if (v.result == SPELL_CAST_OK)
                ++executed;
            else
                ++rejected;
        }

        _stats.totalExecuted += executed;
        _stats.totalRejected += rejected;

        if (_debug && !prepBatch.empty())
            LOG_INFO("server.loading", "SpellBatch: batch#{} prepare: total={} executed={} rejected={} expired={}",
                _stats.batchCount, prepBatch.size(), executed, rejected, _stats.totalExpired);
    }

    // -----------------------------------------------------------------------
    // Phase 3: cast queue — cast-time spell effects deferred from Spell::update()
    //
    // We iterate the live _castQueue, nulling each entry before calling cast()
    // so that if cast() triggers destruction of another queued spell,
    // RemoveFromCastQueue() can safely null it out rather than leaving a
    // dangling pointer for our next iteration step.
    // -----------------------------------------------------------------------
    if (!_castQueue.empty())
    {
        uint32 castFired = 0;

        // Iterate by index; RemoveFromCastQueue() may null entries at any index.
        for (size_t i = 0; i < _castQueue.size(); ++i)
        {
            Spell* spell = _castQueue[i].spell;
            bool skipCheck = _castQueue[i].skipCheck;

            if (!spell)
                continue;

            // Null out before calling cast() to prevent re-entry from destructor.
            _castQueue[i].spell = nullptr;

            // Always skipCheck=true: batch effects are atomic — a spell that
            // completed its cast time must apply regardless of caster state
            // changes caused by earlier spells in the same tick (e.g. mutual
            // Polymorph: caster B is already a sheep when their cast() fires,
            // but CheckCast would wrongly reject it).
            spell->cast(true);
            ++castFired;
        }

        _castQueue.clear();
        _stats.totalCastFired += castFired;

        if (_debug && castFired > 0)
            LOG_INFO("server.loading", "SpellBatch: batch#{} cast-effects fired={}",
                _stats.batchCount, castFired);
    }

    // Flush deferred aura charge drops (ghost-charge resolution).
    // All spells in the batch have already resolved their effects; now consume
    // the single-charge mods that were held open during processing.
    for (Aura* aura : _deferredChargeDrops)
        aura->DropCharge(AURA_REMOVE_BY_EXPIRE);
    _deferredChargeDrops.clear();

    _processing = false;
}
