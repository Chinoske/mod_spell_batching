# mod-spell-batching

Módulo para AzerothCore que implementa **spell batching** al estilo Vanilla WoW (1.12),
reproduciendo el comportamiento de ventanas de ~400 ms donde todos los efectos de hechizo
dentro del mismo tick resuelven de forma simultánea.

---

## Compatibilidad

| Campo | Valor |
|---|---|
| **AzerothCore** | 3.0.0 — commit `bf770c9` o superior |
| **WoW Client** | 3.3.5a (Wrath of the Lich King) |
| **Plataforma** | Windows / Linux |

> El módulo fue desarrollado y probado sobre el commit `bf770c9` de AzerothCore.
> Commits posteriores pueden requerir ajustar los offsets del `core.patch`.

---

## ¿Qué es el Spell Batching?

En el servidor original de Vanilla WoW (parche 1.12), los hechizos no se procesaban
en tiempo real. El servidor acumulaba todos los hechizos lanzados durante una ventana
de aproximadamente **400 milisegundos** y los resolvía todos al mismo tiempo al final
de dicha ventana.

Esto producía interacciones PvP imposibles en versiones posteriores del juego:

- **Mutual kill**: dos jugadores se matan simultáneamente — ambos mueren.
- **Mutual CC**: dos Polymorphs cruzados convierten a ambos jugadores en oveja al
  mismo tiempo.
- **Counterspell race**: dos Counterspells simultáneos lockean la escuela de ambos magos.
- **Ghost charge**: un aura de carga única (Divine Favor, Hot Streak, etc.) puede
  beneficiar a múltiples hechizos que completan su cast en el mismo tick.

En WotLK estándar, el primer paquete que llega al servidor siempre gana. Este módulo
restaura el comportamiento de Vanilla.

---

## Arquitectura

El módulo intercepta hechizos en **tres puntos** del ciclo de vida de un spell.

### Punto 1 — Opcode handler (inicio del cast)

`HandleCastSpellOpcode` → `QueueSpell()` en lugar de `spell->prepare()`

Cuando un jugador presiona un hechizo, en lugar de ejecutarlo inmediatamente, se
añade a la cola de ese jugador. Al llegar el siguiente tick de batch el manager
ejecuta un ciclo de dos fases:

```
Phase 1 — VALIDATE
  Para cada spell en cola:
    CheckCast() contra el estado actual del mundo.
    Si el objetivo está vivo y en rango → marcar como válido.

Phase 2 — EXECUTE
  Para cada spell validado (en orden de llegada):
    spell->prepare(skipInitialCheck=true)
    El skip evita que un heal anterior invalide el siguiente daño.
```

Esto garantiza que todos los hechizos del mismo tick ven el mismo estado del mundo
en el momento de la validación, no el estado alterado por hechizos anteriores del
mismo batch.

### Punto 2 — `Spell::update()` (efectos de spells con cast time)

Cuando el temporizador de un hechizo con cast time llega a cero, el motor normalmente
llama `cast()` de forma inmediata. El módulo **difiere** esa llamada hasta el siguiente
tick de batch:

```
m_timer == 0 en Spell::update()
  → sSpellBatchMgr->ShouldBatchCast() == true
  → sSpellBatchMgr->QueueCast(this, skipCheck)   // defer
  // cast() se llama en Phase 3 del próximo batch tick
```

Esto significa para un Frostbolt de 2.5 s:
- La **barra de cast** empieza inmediatamente (el cliente es fiel).
- El **daño** aplica en el siguiente tick de batch tras completar el cast.

### Punto 3 — Phase 3 del batch (cast queue)

```
Phase 3 — CAST EFFECTS
  Para cada spell en el cast queue:
    spell->cast(true)   // skipCheck=true — atómico, no re-valida condiciones
                        // que pudieron cambiar dentro del mismo tick
```

`skipCheck=true` es crítico para el mutual kill y el mutual Polymorph: si el
primer spell del tick mata o CC al objetivo del segundo spell, el segundo igual
aplica porque sus efectos son parte del mismo tick atómico.

### Tick de intervalo fijo

El acumulador siempre avanza, independientemente de si hay spells en cola:

```cpp
_accumulator += diff;
if (_accumulator < _windowMs)
    return;
_accumulator %= _windowMs;   // preservar remainder — sin drift acumulado
```

Esto produce un reloj fijo de servidor, no una ventana deslizante que solo corre
cuando hay spells pendientes.

---

## Ghost Charge

Algunas habilidades son **auras de carga única** (spell mods con 1 carga): se consumen
cuando el jugador lanza un hechizo elegible. Con spell batching, si dos hechizos
elegibles completan su cast dentro del mismo tick de 400 ms, ambos ven la carga como
disponible. La carga se consume **una sola vez** al finalizar el tick.

### Cómo funciona internamente

El consumo de carga ocurre en `Player::RemoveSpellMods()`, que es llamada al final
de `Spell::cast()`. Durante el procesamiento del batch (`_processing == true`), en
lugar de llamar `DropCharge()` inmediatamente, el módulo lo difiere:

```
Spell A cast() → RemoveSpellMods() → IsProcessing() == true → DeferChargeDrop(aura)
Spell B cast() → RemoveSpellMods() → IsProcessing() == true → DeferChargeDrop(aura) (ya en set, ignorado)
FlushDeferredChargeDrops() → aura->DropCharge() una sola vez
_processing = false
```

### Condición de timing

Ambos hechizos deben completar su cast dentro de la **misma ventana de 400 ms**:

```
Ventana de 400 ms
├── t=0 ms    Spell A (cast-time) completa → entra al cast queue
├── t=50 ms   Jugador presiona Spell B (instant) → entra al prepare queue
└── t=400 ms  BATCH TICK
              ├── Phase 2: Spell B dispara → aura disponible → crit → DeferChargeDrop
              ├── Phase 3: Spell A dispara → aura aún disponible (diferida) → crit
              └── Flush: aura consumida una sola vez → ambos critaron
```

Si Spell B se presiona mucho antes (más de 400 ms antes de que Spell A complete),
caen en batches distintos y el ghost charge no aplica — comportamiento idéntico
a cómo funcionaba en Vanilla 1.12.

### Ghost Charges por clase

#### Paladin
| Aura | Hechizos elegibles | Efecto |
|---|---|---|
| **Divine Favor** | Holy Light, Flash of Light, Holy Shock | Ambos garantizan crítico |
| **Infusion of Light** | Flash of Light, Holy Light | Ambos reciben reducción de cast time |

**Escenario clásico — Divine Favor:**
1. Activar Divine Favor.
2. Iniciar cast de Holy Light (2.5 s).
3. Presionar Holy Shock en los **últimos ~400 ms** del cast de Holy Light.
4. Ambos hechizos critan gracias al ghost charge.

#### Mago
| Aura | Hechizos elegibles | Efecto |
|---|---|---|
| **Presence of Mind** | Cualquier spell con cast time | Ambos se vuelven instantáneos |
| **Hot Streak** | Pyroblast | Ambos Pyroblast son instantáneos |
| **Brain Freeze** | Frostfire Bolt, Fireball | Ambos instantáneos y sin coste de maná |
| **Missile Barrage** | Arcane Missiles | Ambos canales instantáneos y más baratos |

#### Druida
| Aura | Hechizos elegibles | Efecto |
|---|---|---|
| **Clearcasting** (Omen of Clarity) | Cualquier spell elegible | Ambos sin coste de maná |
| **Nature's Grace** | Siguiente spell con cast time | Ambos reciben −0.5 s de cast time |

#### Chamán
| Aura | Hechizos elegibles | Efecto |
|---|---|---|
| **Elemental Focus** | Próximos 2 spells | Spells en el batch sin coste de maná |
| **Tidal Waves** | Greater Healing Wave, Healing Wave | Ambos reciben bonificación de cast time |

#### Sacerdote
| Aura | Hechizos elegibles | Efecto |
|---|---|---|
| **Surge of Light** | Smite | Ambos Smite instantáneos |
| **Serendipity** | Greater Heal, Prayer of Healing | Ambos reciben stacks de reducción de cast time |

#### Brujo
| Aura | Hechizos elegibles | Efecto |
|---|---|---|
| **Nightfall** | Shadow Bolt | Ambos Shadow Bolt instantáneos |
| **Backlash** | Shadow Bolt | Ambos instantáneos tras recibir crítico melee |
| **Decimation** | Soul Fire | Ambos Soul Fire con cast time reducido |

#### Guerrero
| Aura | Hechizos elegibles | Efecto |
|---|---|---|
| **Bloodsurge** | Slam | Ambos Slam instantáneos |
| **Sudden Death** | Execute | Execute disponible fuera del 20 % HP en ambos |
| **Taste for Blood** | Overpower | Ambos Overpower disponibles |

#### Cazador
| Aura | Hechizos elegibles | Efecto |
|---|---|---|
| **Lock and Load** | Explosive Trap, Immolation Trap | Las 2 cargas se preservan para ambos spells del tick |
| **Cobra Strikes** | Ataques del pet | Ambos ataques garantizan crítico |

#### Death Knight
| Aura | Hechizos elegibles | Efecto |
|---|---|---|
| **Rime / Freezing Fog** | Howling Blast | Ambos gratuitos e instantáneos |
| **Sudden Doom** | Death Coil | Ambos sin coste de runas |
| **Killing Machine** | Frost Strike, Obliterate | Ambos garantizan crítico |

#### Pícaro
| Aura | Hechizos elegibles | Efecto |
|---|---|---|
| **Ruthlessness** | Finishing moves | Ambos generan combo point adicional |
| **Relentless Strikes** | Finishing moves | Ambos restauran energía |
| **Initiative** | Openers (Ambush, Garrote…) | Ambos generan combo point extra |

---

## Interacciones PvP por clase

Las siguientes interacciones ocurren cuando dos jugadores usan habilidades el uno
contra el otro dentro de la misma ventana de 400 ms. La columna "Con batching"
describe el resultado que este módulo produce.

### Guerrero
| Escenario | Sin batching | Con batching |
|---|---|---|
| Charge vs Charge | El primero llega, el otro falla | Ambos stuneados simultáneamente |
| Intercept vs Intercept | El primero aplica | Ambos aplican el stun |
| Charge vs daño mortal | El orden decide quién muere primero | Ambos efectos aplican en el mismo tick |
| Intimidating Shout vs Intimidating Shout | El primero aterra al otro | Ambos sienten el miedo |

### Mago
| Escenario | Sin batching | Con batching |
|---|---|---|
| Polymorph vs Polymorph | El primero convierte al otro; el segundo falla | Ambos convertidos en oveja simultáneamente |
| Counterspell vs Counterspell | El primero lockea la escuela del otro | Ambos lockean la escuela del otro |
| Frostbolt vs Frostbolt | El primero puede matar antes de que llegue el segundo | Ambos daños aplican en el mismo tick |
| Spellsteal vs Spellsteal | El primero roba el buff | Ambos roban el buff del otro |

### Paladin
| Escenario | Sin batching | Con batching |
|---|---|---|
| Hammer of Justice vs HoJ | El primero stuna al otro | Ambos stuneados simultáneamente |
| Repentance vs Repentance | El primero CC al otro | Ambos en CC simultáneo |
| Hammer of Wrath vs HoW | Solo uno ejecuta si el otro está bajo 20 % | Ambos pueden ejecutar si ambos están bajo 20 % |

### Sacerdote
| Escenario | Sin batching | Con batching |
|---|---|---|
| Psychic Scream vs Psychic Scream | El primero aterra al otro | Ambos huyen simultáneamente |
| Silence vs Silence | El primero silencia al otro | Ambos silenciados |

### Chamán
| Escenario | Sin batching | Con batching |
|---|---|---|
| Hex vs Hex | El primero hexea al otro | Ambos hexeados |
| Frost Shock vs Frost Shock | El primero ralentiza al otro | Ambos ralentizados |

### Druida
| Escenario | Sin batching | Con batching |
|---|---|---|
| Cyclone vs Cyclone | El primero CC al otro | Ambos en Cyclone simultáneo |
| Entangling Roots vs Entangling Roots | El primero rootea al otro | Ambos rooteados |

### Pícaro
| Escenario | Sin batching | Con batching |
|---|---|---|
| Kidney Shot vs Kidney Shot | El primero stuna al otro | Ambos stuneados |
| Blind vs Blind | El primero ciega al otro | Ambos cegados |
| Kick vs Kick (interrupt) | El primero interrumpe al otro | Ambos interrumpidos |

### Death Knight
| Escenario | Sin batching | Con batching |
|---|---|---|
| Death Grip vs Death Grip | El primero jala al otro | Ambos efectos de desplazamiento aplican |
| Strangulate vs Strangulate | El primero silencia al otro | Ambos silenciados |

---

## Curación vs daño (heal racing)

Con spell batching, un heal y un spell de daño que aplican en el mismo tick resuelven
de forma simultánea. Ambos efectos son validados antes de que ninguno ejecute, por lo
que el estado del objetivo en el momento de la validación determina si los spells son
válidos, no el estado tras aplicar el primer spell.

| Escenario | Resultado |
|---|---|
| Jugador en 1 HP — daño letal y heal llegan en el mismo tick | Ambos aplican: si el daño supera el HP tras el heal → muere; si el heal supera el daño → sobrevive |
| Healer y DPS apuntan al mismo objetivo en el mismo tick | Ambos efectos aplican sin que uno invalide al otro |
| Dos heals sobre el mismo objetivo en el mismo tick | Ambos heals aplican (skipInitialCheck garantiza que el segundo heal no sea rechazado por condición alterada por el primero) |

---

## Qué se batchea y qué no

| Tipo de spell | ¿Batcheado? | Motivo |
|---|---|---|
| Spells instantáneos del jugador (no triggered) | ✅ Sí | Opcode handler → prepare queue |
| Spells con cast time del jugador — inicio del cast | ✅ Sí | Opcode handler → prepare queue |
| Spells con cast time del jugador — efectos | ✅ Sí | `Spell::update()` → cast queue |
| Finishing moves, shots, AoE del jugador | ✅ Sí | Casts normales del jugador |
| Triggered / procs del servidor | ❌ No | No son iniciados por el cliente |
| Spells pasivos | ❌ No | Auras always-on, irrelevante |
| Spells canalizados (Mind Flay, Blizzard…) | ❌ No | Sistema de ticks propio |
| Auto Shot / Wand Shoot | ❌ No | Auto-repeat, ritmo propio |
| Heroic Strike / Cleave / Maul (on-next-swing) | ❌ No | Atado al timer de autoataque |
| Spells de vehículo | ❌ No | Habilidades del vehículo, no del jugador |
| Spells de pet | ❌ No | `HandlePetCastSpellOpcode` separado |
| Spells de totem | ❌ No | Server-side AI |
| Spells de NPC | ❌ No | No son input del jugador |

---

## Core patch

El archivo `core.patch` documenta los cambios necesarios en el core de AzerothCore.
Toca **5 archivos**:

| Archivo | Cambio |
|---|---|
| `Spell.h` | Agrega parámetro `skipInitialCheck` a `prepare()` |
| `Spell.cpp` | Include, cleanup en destructor, defer `cast()` en prepare() (instant) y update() (cast-time) |
| `SpellHandler.cpp` | Queue spells en el opcode handler; cancela del queue en `CMSG_CANCEL_CAST` |
| `Unit.cpp` | Guard en `InterruptSpell()`: no interrumpe spells que ya están en el cast queue (mutual Polymorph) |
| `Player.cpp` | Guard en `RemoveSpellMods()`: difiere el consumo de cargas durante el batch (ghost charge) |

---

## Instalación

1. Copia esta carpeta a `modules/mod-spell-batching/` en tu árbol de AzerothCore.

2. Aplica el patch del core:
   ```bash
   git apply modules/mod-spell-batching/core.patch
   ```
   Si los offsets están desactualizados, aplica los hunks manualmente siguiendo
   los comentarios dentro del archivo `core.patch`.

3. Re-ejecuta CMake y compila:
   ```bash
   mkdir -p build && cd build
   cmake .. -DCMAKE_BUILD_TYPE=RelWithDebInfo -DMODULES=static
   make -j$(nproc) && make install
   ```

4. Activa el módulo en el config generado (`mod_spell_batching.conf`):
   ```ini
   SpellBatch.Enable = 1
   SpellBatch.Window = 400
   ```

---

## Configuración

| Clave | Defecto | Descripción |
|---|---|---|
| `SpellBatch.Enable` | `0` | Activa el módulo |
| `SpellBatch.Window` | `400` | Ventana de batch en milisegundos |
| `SpellBatch.MaxQueuePerPlayer` | `5` | Máx. spells en cola por jugador; los que superan el límite se lanzan de forma normal |
| `SpellBatch.Dedup` | `1` | Si el mismo spell se encola dos veces, reemplaza la entrada anterior |
| `SpellBatch.Debug` | `0` | Log detallado por spell (`SpellBatch.Debug = 1` para activar) |

### Recomendaciones de Window

| Uso | Window recomendado |
|---|---|
| Feeling Vanilla 1.12 auténtico | `400` ms |
| Servidores WotLK con PvP competitivo | `100`–`150` ms |
| Solo PvE | No importa; `400` ms funciona sin problema |

---

## Testing

### Mutual kill
1. Dos jugadores en arena, ambos con 1 HP (`.modify hp 1`).
2. Ambos presionan un spell de daño instantáneo al mismo tiempo.
3. Con batching: ambos mueren simultáneamente.

### Mutual Polymorph
1. Dos magos en arena.
2. Ambos completan el cast de Polymorph en el mismo tick de 400 ms.
3. Con batching: ambos quedan convertidos en oveja.

### Ghost charge (Divine Favor)
1. Activar Divine Favor.
2. Iniciar cast de Holy Light.
3. Presionar Holy Shock **en los últimos ~400 ms** del cast.
4. Ambos hechizos deben critar.

### Logs de debug
Activar `SpellBatch.Debug = 1` y buscar en `Server.log`:

```
SpellBatch: queued spell=12826 caster=... queueSize=1
SpellBatch: batch#N prepare: total=2 executed=2 rejected=0 expired=0
SpellBatch: cast-effect deferred spell=12826
SpellBatch: cast-effect deferred spell=12826
SpellBatch: batch#N+1 cast-effects fired=2
```

`total=2 executed=2` y `cast-effects fired=2` confirman que dos spells resolvieron
en el mismo tick.

---

## Garantías de seguridad

- **Puntero colgante imposible**: `Spell::~Spell()` llama `RemoveFromCastQueue(this)`,
  por lo que un spell cancelado o interrumpido nunca es llamado desde el cast queue.
- **Nulled antes de cast()**: cada entrada del cast queue se anula *antes* de llamar
  `cast()`, de modo que si los efectos de un spell destruyen otro spell del queue, el
  destructor marca su entrada como null y el iterador lo omite de forma segura.
- **Sin re-batching**: `ShouldBatchCast()` devuelve `false` mientras `_processing == true`,
  impidiendo que los spells que disparan dentro del batch vuelvan a ser batcheados.
- **Cola llena = fallback**: si la cola de un jugador está llena (`MaxQueuePerPlayer`),
  el spell excedente se lanza de forma normal sin ser descartado silenciosamente.
- **Expiración**: spells que llevan más de `Window * 2` ms en cola son descartados para
  evitar que spells obsoletos disparen en condiciones de lag severo.
- **Ghost charge atómico**: el consumo de cargas de spell mods se difiere hasta que
  todos los efectos del batch han resuelto, garantizando que el set de auras consumidas
  sea consistente con el estado al inicio del tick.
