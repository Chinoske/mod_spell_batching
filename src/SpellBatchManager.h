#ifndef MOD_SPELL_BATCHING_SPELL_BATCH_MANAGER_H
#define MOD_SPELL_BATCHING_SPELL_BATCH_MANAGER_H

#include "Define.h"
#include "ObjectGuid.h"
#include "SharedDefines.h"
#include "Spell.h"
#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class Aura;

class SpellInfo;
class Unit;

// ---------------------------------------------------------------------------
// Deferred prepare() — instant spells queued at the opcode handler level.
// ---------------------------------------------------------------------------
struct QueuedSpell
{
    ObjectGuid casterGuid;
    ObjectGuid moverGuid;
    uint32 spellId = 0;
    uint8 castCount = 0;
    TriggerCastFlags triggerFlags = TRIGGERED_NONE;
    SpellCastTargets targets;
    uint64 queuedAtMs = 0;
};

struct BatchedSpellValidation
{
    QueuedSpell queued;
    SpellInfo const* spellInfo = nullptr;
    SpellCastResult result = SPELL_FAILED_ERROR;
};

// ---------------------------------------------------------------------------
// Deferred cast() — cast-time spells whose timer expired and are waiting for
// the next batch tick before effects are applied.
// ---------------------------------------------------------------------------
struct QueuedCast
{
    Spell* spell = nullptr;
    bool skipCheck = false;
};

// ---------------------------------------------------------------------------
// Statistics
// ---------------------------------------------------------------------------
struct SpellBatchStats
{
    uint32 totalQueued = 0;         // spells added to the prepare queue
    uint32 totalExecuted = 0;       // spells successfully cast
    uint32 totalRejected = 0;       // spells that failed CheckCast at batch time
    uint32 totalExpired = 0;        // spells that exceeded the expiry window
    uint32 totalDeduplicated = 0;   // same spell queued twice; older replaced
    uint32 totalDropped = 0;        // queue full; spell fell through to normal path
    uint32 totalCastQueued = 0;     // cast-time effects deferred to next tick
    uint32 totalCastFired = 0;      // deferred cast() calls executed
    uint32 batchCount = 0;
};

// ---------------------------------------------------------------------------
// SpellBatchManager
// ---------------------------------------------------------------------------
class SpellBatchManager
{
public:
    void LoadConfig(bool reload);
    void Update(uint32 diff);

    bool IsEnabled() const { return _enabled; }
    bool IsProcessing() const { return _processing; }
    uint32 GetWindowMs() const { return _windowMs; }

    // Opcode-handler path: should we defer this spell's prepare()?
    bool ShouldBatch(Unit* caster, SpellInfo const* spellInfo, TriggerCastFlags triggerFlags) const;

    // cast() path: should we defer this spell's effect application?
    bool ShouldBatchCast(Unit* caster, SpellInfo const* spellInfo, TriggerCastFlags flags) const;

    // Returns true  → spell accepted, caller must NOT call prepare().
    // Returns false → queue full, caller should fall through to normal cast.
    bool QueueSpell(QueuedSpell const& queued);

    // Cancel a spell from the prepare queue (e.g. CMSG_CANCEL_CAST).
    bool CancelQueuedSpell(ObjectGuid const& casterGuid, uint32 spellId);

    // Clear all pending spells for a player (called on logout).
    void ClearPlayerQueue(ObjectGuid const& casterGuid);

    // Enqueue a spell whose cast timer has expired.
    void QueueCast(Spell* spell, bool skipCheck);

    // Called from Spell::~Spell() to prevent dangling-pointer access.
    void RemoveFromCastQueue(Spell* spell);

    // Called from Unit::InterruptSpell() — spells in the cast queue have
    // already completed their cast time and must not be cancelled.
    bool IsInCastQueue(Spell const* spell) const;

    // Called from Player::RemoveSpellMods() — defer single-charge aura removal
    // so all spells in the same batch tick see the aura as available
    // (Vanilla "ghost charge" behavior: Divine Favor, Hot Streak, etc.).
    void DeferChargeDrop(Aura* ownerAura);

    void ProcessBatch();

    SpellBatchStats const& GetStats() const { return _stats; }
    void ResetStats() { _stats = SpellBatchStats{}; }
    uint32 GetTotalQueueSize() const;

private:
    using PlayerQueue = std::deque<QueuedSpell>;

    BatchedSpellValidation Validate(QueuedSpell const& queued) const;
    void ExecutePrepared(BatchedSpellValidation const& validation) const;

    // Deferred prepare() per player
    std::unordered_map<ObjectGuid, PlayerQueue> _playerQueues;

    // Deferred cast() — spell effects waiting for the next tick
    std::vector<QueuedCast> _castQueue;

    // Aura charges deferred during batch so all spells in the same tick
    // benefit from single-charge mods before they are consumed.
    std::unordered_set<Aura*> _deferredChargeDrops;

    uint32 _accumulator = 0;
    uint32 _windowMs = 400;
    uint32 _maxQueuePerPlayer = 5;
    uint32 _maxExpiryMs = 0;
    bool _enabled = false;
    bool _debug = false;
    bool _dedup = true;
    bool _processing = false;

    SpellBatchStats _stats;
};

extern SpellBatchManager* sSpellBatchMgr;

#endif
