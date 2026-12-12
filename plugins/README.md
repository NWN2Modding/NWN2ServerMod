# Ported NWNX4 plugins

NWNX4 plugins rebuilt against NWN2ServerMod's C ABI, for the 64-bit NWN2:EE server.

These are ports, not rewrites. The script-facing contract is the same as NWNX4's, so a module's
existing `NWNXGetInt`/`NWNXSetString` calls keep working. Where something had to change, it is
called out below and in a comment at the top of the file.

## Building

These build separately from the loader - the top-level `CMakeLists.txt` does not include this
directory, and `plugins/CMakeLists.txt` can be configured on its own. `NWN2Plugin` is header-only
and a plugin links no loader library, so a port needs the SDK's include directory and two support
translation units and nothing else.

From the repository root:

```bash
cmake -S plugins -B plugins/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl
cmake --build plugins/build
```

`LOADER_SOURCE` defaults to this repository's own `src`. Add
`-DLOADER_SOURCE="/path/to/another/NWN2ServerMod/src"` to build these against a different checkout.

Run it from an x64 Developer prompt, or the compiler will not be found. Both `C` and `CXX` must be
the same compiler — SQLite is C, and CMake refuses a build that mixes clang-cl with MSVC.

DLLs land in `plugins/build/bin`.

## Installing

Add the DLL to the `plugins` list in `nwn2mod.config`:

```yaml
plugins:
  - "C:/path/to/xp_time.dll"
  - "C:/path/to/xp_srvadmin.dll"
  - "C:/path/to/xp_sqlite.dll"
  - "C:/path/to/xp_funcs.dll"
  - "C:/path/to/xp_profiler.dll"
  - "C:/path/to/xp_pickpocket.dll"
  - "C:/path/to/xp_objectattributes.dll"
  - "C:/path/to/xp_bugfix.dll"
```

`xp_sqlite` and `xp_mysql` both register as `SQL`, so load one or the other - or change `class` in
one of their configs if you genuinely want both.

Each plugin writes its log next to its own DLL, and reads its config from there too. The loader
log names every plugin it loaded and the ID it registered under, which is the quickest way to
confirm a plugin is actually live.

---

## xp_time

High-resolution named timers. Registers as **`TIME`**.

```nwscript
NWNXSetString("TIME", "START", sName, 0, "");   // start or restart a timer
NWNXGetString("TIME", "STOP",  sName, 0);       // elapsed microseconds, and forget the timer
NWNXGetString("TIME", "QUERY", sName, 0);       // elapsed microseconds, timer keeps running
```

`nwnx_time.nss` appends `ObjectToString(oObject)` to the name, so timers are per-object without
the plugin knowing anything about objects.

Unchanged from NWNX4 apart from the plugin interface.

---

## xp_srvadmin

Drives the server's admin dialog by sending it window messages. Registers as **`SRVADMIN`**.

Every function is available through either `NWNXSetString` (fire and forget) or `NWNXGetInt`
(returns 1 if the action was carried out, 0 if not):

| Function | Parameter |
| --- | --- |
| `BOOTPLAYER` | player name |
| `BANPLAYERNAME` | player name |
| `BANPLAYERIP` | player name |
| `BROADCASTSERVERMESSAGE` | message |
| `SETPLAYERPASSWORD` | password |
| `SETDMPASSWORD` | password |
| `SETADMINPASSWORD` | password |
| `SETELC` | `true` / `false` |
| `SETDISABLEOVERRIDE` | `true` / `false` |
| `SETDISABLECUSTOMGUI` | `true` / `false` |
| `SHUTDOWNNWN2SERVER` | — |

### Changes from NWNX4

**`BANPLAYERCDKEY` is gone.** The 64-bit server's dialog has no Ban CD-Key button, and the control
that inherited its ID bans by IP instead. Calling it logs an explanation and returns 0 rather than
quietly banning the wrong way. Use `BANPLAYERIP` or `BANPLAYERNAME`.

**Two new functions.** `SETDISABLEOVERRIDE` and `SETDISABLECUSTOMGUI` drive checkboxes the 32-bit
server never had.

Checkboxes are set by reading the current state and clicking only if it differs — `BM_SETCHECK`
would change the box without telling the dialog, so the server would not act on it. The state is
read back after the click, so a click the dialog ignored is reported as a failure rather than as
the success it was asked for.

---

## xp_sqlite

SQL from NWScript, backed by SQLite. Registers as **`SQL`** by default.

Use `nwnx_sql.nss` from this directory rather than NWNX4's — see the compatibility note below.

### Configuration

Optional. Without `xp_sqlite.yml` next to the DLL, the defaults apply. See the shipped
`xp_sqlite.yml` for the full annotated reference; briefly:

| Key | Default | Notes |
| --- | --- | --- |
| `class` | `SQL` | the name scripts call this plugin by |
| `file` | `sqlite.db` | relative paths resolve against the DLL's directory |
| `journal_mode` | unset | SQLite's default (`delete`); `wal` is faster and more crash-resistant |
| `synchronous` | unset | SQLite's default (`full`), the most durable setting |
| `wrap_transaction` | `false` | see the warning below |

The database defaults to sitting beside the DLL rather than in the game's install directory,
where the engine keeps its own campaign databases. Nothing good comes of mixing the two.

`journal_mode` and `synchronous` are left unset deliberately. SQLite's own defaults are the most
durable combination it offers, and this plugin does not quietly trade that for speed.

### wrap_transaction

> **Do not turn this on for a database holding player data.**
>
> It wraps the server's entire run in one transaction: `BEGIN` at startup, `COMMIT` at shutdown.
> Nothing is committed in between, so a crash, a power loss, or killing the process loses **every
> write since the server started** — not the last few seconds, the whole session.

### Changes from NWNX4

**Stock SQLite 3.53.4 instead of a patched 3.3.17.** NWNX4 shipped SQLite from 2007 with a local
patch to `sqlite3.c` that invented an extended error code, `SQLITE_ERROR_OPENSTMT`, so a refused
`COMMIT` would arrive as an `SQLITE_ERROR` variant rather than `SQLITE_BUSY`. This port uses stock
SQLite, so the amalgamation can be updated by dropping in a newer one with no patch to reapply.

**A failed statement now reports failure.** NWNX4 handled only `SQLITE_ERROR` and fell out of its
switch to "success" for anything else — including `SQLITE_BUSY`, which is what a refused `COMMIT`
actually returns. A commit that did not happen was reported to the script as though it had.
Anything that is not `SQLITE_DONE` or `SQLITE_ROW` is now a failure.

**`Fetch` checks for a statement first.** The original called `sqlite3_step` unconditionally, and
`sqlite3_step(NULL)` crashes.

**`GETDATA` uses the column's byte count** rather than relying on null termination, so a `TEXT`
value containing an embedded null survives. The original's fixed buffer could not carry one.

---

## nwnx_sql.nss: the one compatibility break

`plugins/common/nwnx_sql.nss` is NWNX4's file with two changes, so it diffs cleanly against upstream.

The one that matters:

```nwscript
// NWNX4
void SQLStoreObject(object oObject) { StoreCampaignObject("NWNX", "-", oObject); }

// here
void SQLStoreObject(object oObject) { StoreCampaignObject(SQL_PLUGIN, "-", oObject); }
```

NWNX4 treated `"NWNX"` as a magic campaign name routed to whichever plugin handled SCORCO — a
second name, separate from the function class. NWN2ServerMod routes SCORCO by plugin ID, so a
plugin answers to exactly one name.

**If you port a module from NWNX4 and objects silently stop persisting, this is why.** Scalar
persistence is unaffected; it never went through SCORCO.

The other change is cosmetic: the plugin name is the constant `SQL_PLUGIN` rather than `"SQL"`
repeated eleven times, so changing `class` in the config means editing one line.

---

## xp_funcs

Reads fields out of serialized game objects. Registers as **`FUNCS`**.

Use `nwnx_funcs.nss` from this directory.

```nwscript
int GetCreatureSoundSet(object oCreature);                                  // as NWNX4
int GetCreatureFieldInt(object oCreature, string sLabel, int nDefault = 0); // new
```

`GetCreatureSoundSet` has NWNX4's signature and meaning. `GetCreatureFieldInt` returns any integer
field by its GFF label — `Appearance_Type`, `Gender`, `FactionID`, and so on. The labels are the
ones in the `.UTC` blueprint, which the toolset or any GFF editor will show.

### Changes from NWNX4

**No engine addresses.** The original found the creature through a hardcoded `CAppManager`
pointer and `CServerExoApp::GetCreatureByGameObjectID`, then called `CNWSCreature::GetSoundSet`.
That middle function cannot be resolved by signature on x64 — it is one of 36 byte-identical
siblings generated from the same template, differing only in a RIP-relative displacement.

None of it is necessary. `SoundSetFile` is a field in the creature's own serialized form, so this
port asks the engine to serialize the creature through SCORCO and reads the field out of the GFF.
That works identically on the GOG and Steam builds and cannot be moved by a future patch, because
GFF is the module file format.

It is also closer to the truth than the original: SCORCO serializes live state rather than the
blueprint, so anything that changed a creature's soundset at runtime is reflected.

Verified on both an NPC and a player character — NWN2 will serialize a PC through SCORCO, which
NWN1 refused to do.

### Cost

A member read became a serialization of the whole creature — tens of KB per call, measured at 35 KB
for an NPC and 41 KB for a player. That is irrelevant for the occasional soundset lookup and would
hurt badly in a loop over every creature in an area. **Cache the result** if you need it repeatedly
for the same creature.

### Limits

Only types stored inline in the GFF field entry can be read: the integer types up to 32 bits.
Strings, floats and nested structs keep an *offset* in that slot instead, so returning it as a
value would be nonsense — those log the type and return nothing rather than guessing.

---

## xp_mysql

SQL from NWScript, backed by MySQL or MariaDB. Registers as **`SQL`** by default, so it and
`xp_sqlite` cannot both be loaded unless one has its `class` changed.

**Not yet run against MySQL itself.** The C API is the same and the schema restored identically,
but that validation is still outstanding.

### Building

This is the only port with a prerequisite, and it is skipped rather than fatal when absent, so the
other seven still build with no setup:

```bash
vcpkg install libmariadb:x64-windows-static
cmake -S plugins -B plugins/build -DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake
```

Or point `-DMARIADB_CONNECTOR_ROOT=<prefix>` at any existing connector. NWNX4 uses the same
library via vcpkg, so an NWNX4 build tree already has one.

Building the connector from source was tried and abandoned: its bundled zlib predates CMake 4, and
several sources include `windows.h` ahead of `winsock2.h`, which clang-cl rejects. vcpkg carries
patches for both.

### Configuration

See the shipped `xp_mysql.yml`. `server` defaults to `localhost`, matching NWNX4.

### Changes from NWNX4

**Objects are bound as parameters rather than escaped into the statement.** NWNX4 built the SCO
statement with `sprintf(pSQL, scorcoSQL.c_str(), Data)`, which meant the script's statement was
used as a printf format string, the buffer could overflow, and the object went in as a quoted
literal escaped against the connection charset. The last of those is what ties modules using
SCORCO to a permissive charset such as latin1. This port uses `MYSQL_TYPE_LONG_BLOB`, so none of
it applies, and the script's `%s` is rewritten to a parameter marker so no module script changes.

**`FETCHMODE` no longer frees the result set it is reading.** The original freed it and left the
member dangling for the next `Fetch` or `GetData`.

**`Disconnect` clears the connection pointer,** so the "not connected" guards actually guard.

**Reconnect also triggers on `CR_SERVER_LOST` (2013), not only `CR_SERVER_GONE_ERROR` (2006).**
2006 is the connection found dead *between* queries; 2013 is it dying *during* one, which is what
a `KILL`, a network blip or a server restart produces. NWNX4 retried only the first, so the second
left the plugin permanently disconnected until the game server was restarted.

Verified by having the connection kill itself and checking the connection id changed:

```
Executing: KILL 94
SQL error: Lost connection to server during query (2013)
reconnecting...
```

**`CLIENT_MULTI_STATEMENTS` is opt-in.** NWNX4 had it on always, which turns one injected
semicolon into a second statement the server will run.

### Silent-corruption reporting

Stored objects that go wrong tend to fail quietly: in game an item simply does not come back. This
port logs the byte count of every store and retrieve, warns when an object exceeds 65535 bytes
(a `BLOB` column truncates past that outside strict `sql_mode`), reports server warnings raised by
a store, and checks that retrieved data is structurally valid GFF.

---

## xp_profiler

Times every script the server runs and periodically logs per-script totals. Registers as
**`PROFILER`**. It has no script-facing functions beyond the generic queries - it watches, and
writes to its own log.

```
script statistics, last 10489 ms
-------------------------------------------------------
nw_c2_default9          257 us        1 calls       257 us/call *
nw_c2_default1          157 us        2 calls        78 us/call *
x2_mod_def_aqu           74 us        5 calls        14 us/call *
-------------------------------------------------------
```

Busiest first, with a `*` marking anything that ran since the previous report. See the shipped
`xp_profiler.yml`: `log_level` 0 disables the hook entirely, 1 gives the periodic table, 2 adds a
line per script call - useful for finding what a specific event runs, not for leaving on.

### Changes from NWNX4

**No assembly.** The original needed a `__declspec(naked)` trampoline because 32-bit `thiscall` put
`this` in `ECX` with arguments on the stack, which C could not express. On x64 `__fastcall` *is* the
convention, so the hook is an ordinary function and the return value of a `StartingConditional`
script is preserved by the language rather than by hand.

**No memory scan.** NWNX4 searched `0x400000`-`0x800000` for a hardcoded byte sequence. This uses a
byte pattern through the loader's `IAddressService`, verified unique in two different Patch 3
server builds at different addresses in each.

**`std::unordered_map` instead of a hand-rolled hash table**, removing 328 lines.

**The script name is validated before use.** It is read from `CVirtualMachine::m_sLastScriptRun` at
a fixed offset, which is only known to be correct for the builds this was developed against. On a
build where that offset is wrong, reading it blindly would hand back garbage or fault the server,
so the plugin checks the memory is committed and readable, that the length is plausible, and that
the text is printable. If any of that fails it disables itself with an explanation and leaves the
server running.

---

## xp_pickpocket

Lets a module script allow or deny a pickpocket attempt. Registers as **`PICK`**.

Set `script` in `xp_pickpocket.yml` to a module script. It runs on every attempt with `OBJECT_SELF`
as the creature doing the pickpocketing, and uses `nwnx_pickpocket.nss`:

```nwscript
#include "nwnx_pickpocket"

void main()
{
    object oTarget = PickpocketGetTarget();
    if (GetIsPC(oTarget)) { PickpocketCancel(); }
}
```

Nothing is hooked until `script` is set, and the log says so rather than failing quietly.


### Changes from NWNX4

Three hardcoded 32-bit addresses became one byte pattern - the loader already provides RunScript,
so only the pickpocket action itself has to be found. The target is read from the engine's actual
structure layout rather than from a hand-reconstructed struct, and every read is bounds-checked, so a
wrong offset on an unverified build fails rather than faulting the server.

---

## xp_objectattributes

Changes a creature's appearance at runtime. Registers as **`OBJECTATTRIBUTES`**.

Use `nwnx_objectattributes.nss`. The object id goes in the fourth argument and the value as the
string:

```nwscript
NWNXSetString("OBJECTATTRIBUTES", "SetHeadVariation", "", ObjectToInt(oCreature), "3");
NWNXSetString("OBJECTATTRIBUTES", "SetBodyTint", "", ObjectToInt(oCreature),
              "NWN2_TintSet[0xRRGGBBAA, 0xRRGGBBAA, 0xRRGGBBAA]");
```

| Function | Value |
| --- | --- |
| `SetHeadVariation`, `SetHairVariation`, `SetTailVariation`, `SetWingVariation`, `SetFacialHairVariation` | a number |
| `SetBodyTint`, `SetHeadTint`, `SetHairTint` | `NWN2_TintSet[0xRRGGBBAA, 0xRRGGBBAA, 0xRRGGBBAA]` |
| `SetRace` | a racial type |

### Changes from NWNX4

The original reached creature fields through a hand-reconstructed 32-bit struct. Every offset here is 
named in the source so it can be checked. Each setter writes the creature's own copy and the stats copy, 
as the original did.

Finding a creature from an object id used to need a hardcoded app-manager pointer. It now resolves
the engine's own accessor, which is in `common/EngineAccess.h` and reusable by other plugins.

Every write is bounds-checked first and reports failure rather than guessing: the offsets are only
known to hold for the builds this was developed against.
---

## xp_bugfix

Server bugfixes and patches. Registers as **`BUGFIX`**, as upstream, so `nwnx_bugfix.nss` keeps
working.

Upstream is a collection of independent patches, each switched by an ini key. This port brings them
over one at a time; every fix is **off unless its key is set** in `xp_bugfix.yml`, and a fix that
cannot verify the code it patches logs why and leaves the server stock.

| Upstream | Here | Status |
| --- | --- | --- |
| `NullDerefCrash2`, `6`, `7`, `8`, `10`, `11`, `12`, `CalcPositionLoop0/1`, `CheckUncompress0` | `crash_fixes` (true/false) | ported; `NullDerefCrash9` and `CheckUncompress1` are fixed in EE x64 |
| `ResolveSafeProjectile`, `FindFace`/`IsValid`, Pathfinder `ClearPath`, spell list counters, `UnpossessFamiliar` | `crash_fixes` | ported; the rest-in-transit, `CalcPath2` and hash table fixes are not needed on EE x64 |
| `InitialAttachmentPointCount` | `initial_attachment_point_count` (1..15, 0 = stock 16) | ported |
| `InitialAreaAABBCount` | `initial_area_aabb_count` (1..1999, 0 = stock 2000) | ported |
| `DatabaseBufferCount` | - | not applicable: EE's campaign database is SQLite |
| `XP_BUGFIX_GAMEOBJARRAY_HOOK` (replacement object table) | `object_cache_bits` (15..24, 0 = off) | ported, as a cache |
| `XP_BUGFIX_LAZY_ITEM_AI_HANDLING` | `lazy_item_ai` (true/false) | ported |
| `AIUpdateThrottle` | `ai_update_throttle` (ms, 0 = off) | ported |
| `XP_BUGFIX_SERVERAI_USES_POINTERS` | - | not ported, see below |
| AuroraServerNWScript's null `RunScriptCallback` | `discard_scripts_run` (true/false) | ported |
| `GetClientObjectByClientId` and `HasFeat` patches | `fast_client_lookup` (true/false) | ported |
| `FacingPrecision` | `facing_precision` (0.5..1, 0 = stock 0.95) | ported |

The object table, lazy items and pointer list were compile-time switches upstream, always on in
srv1's build; here each has a key.
They install in the order listed, and each one works without the others.

`stats_seconds` (default 60, 0 for never) sets how often a fix that keeps statistics writes a
summary line to `xp_bugfix.log`. When the server shuts down, each installed fix also logs its totals
since start, at the server's "Application Shutting Down" line. `log_level` and `log_max_file_size`
work as in every other port.

Neither function in `nwnx_bugfix.nss` is ported yet: `GetIsTLSEnabled` always returns `FALSE` -
TLS rode on upstream's replacement net layer, which does not exist for EE - and
`SetGameObjectUpdateTime` is logged once and ignored.

### crash_fixes

Upstream's null-dereference guards. Each one tests a pointer the stock code uses unchecked and, if
it is NULL, takes a failure path the same function already has. Each is logged once when it first
fires and then at most once a minute with a running count, as `crash avoided: <name> - ...`.
Ported so far:

| Name | Upstream | When the stock server crashes | What happens instead |
| --- | --- | --- | --- |
| `InventoryUnequip` | #6 | a client sends an unequip while it has no game object (not yet zoned in, or leaving) | the handler's own "unequip failed" reply |
| `LevelUpBadFeat` | #10 | a level-up names a feat id `feat.2da` does not define - a hostile client, or a character from before a hak change | the level-up fails with the code `ValidateLevelUp` already uses for invalid level-ups; the log names the feat id |
| `LevelUpNoLuo` | #12 | a level-up message names a level-up object the player does not have | the bookkeeping for it is skipped, as upstream |
| `ExchangeItem` | #7 | `ActionGiveItem` or `ActionTakeItem` runs on something that is not an object - an area or the module | the command returns as it does for a missing item |
| `AcquireItem` | #8 | an item that is not a container is asked to take another item | the acquisition fails |
| `DropTurdAutomap` | #11 | a player leaves while their creature has no automap data | the TURD is left without an automap |
| `UpdateCollider` | #2 | a collider has no AABB manager - "tends to happen when a creature dies while polymorphed" | the collider is not updated that time |
| `NetFrameLength` | `CheckUncompress0` | a peer sends a frame whose message headers claim more bytes than the frame holds - no login needed. Stock reads past the frame, then underflows its byte count and crashes; a length near 4 GB wraps to 0 and hangs it | the rest of that frame is dropped and the frame consumed as usual |
| `PathfinderList` | `CalcPositionLoop0/1` | a pathfinding search's node list is broken - a node went back to the pool while still in use. Stock then hangs on a loop or crashes on NULL or the pool's free list | the walk stops; the log says which (1 loop, 2 NULL, 3 free list, 4 no tail) |
| `OutOfAmmo` | `ResolveSafeProjectile` | a ranged attack resolves with the ammunition slot empty | the function returns |
| `WalkmeshIndex` | `FindFace` hook | a point on or past the area's edge gives a tile index outside the tile grid, in `FindFace` or `IsValid` | that tile is skipped; the log gives the index |

Three more change code in place and have nothing to report when they act:

| Name | Upstream | Stock | Now |
| --- | --- | --- | --- |
| `PathfinderUnqueue` | `Pathfinder_ClearPath`/`Dtor_PatchJmp` | a pathfinder destroyed mid-search stays on the global work queues - the cause of the broken lists `PathfinderList` guards | `ClearPath` always unqueues it |
| `SpellListCount` | the known-spell and spell-slot patches | a spell list with 256 or more entries loops forever while a player's update is built | the four 8-bit counters are 32-bit |
| `FamiliarAutomap` | `UnpossessFamiliar_DisableAutoMapCopy` | unpossessing a familiar copies its automap over the master's without checking the sizes match | the copy is skipped |

Upstream's #9 (`GetItemPtrInRepository`) is not ported: EE's x64 build already tests the pointer.

`PathfinderList` replaces the stock walk rather than guarding it. Upstream detected loops with a
`std::set` of every node visited, allocating on every pathfinding search; this uses Brent's cycle
detection - two pointers and no allocation.

`NetFrameLength` covers both of EE's transports (UDP and AML), whose net layer is a rewrite of the
one upstream patched. Upstream's second net-layer check, an unchecked zlib result, is already fixed
in EE: its `UncompressMessage` checks the header, caps the size at 4 MB, retries once with a bigger
buffer, and drops the message itself on failure.

The first two can be triggered from a client. On x64, `ValidateLevelUp` inlines the feat lookup and
leaves the feat pointer unset rather than NULL when the id is bad, so that fix repeats the lookup's
three checks instead of testing a pointer.

### initial_attachment_point_count and initial_area_aabb_count

Two allocation sizes, each one constant in the server's code. Both arrays grow when they fill, so a
smaller start changes when memory is allocated, not whether it is.

- **Attachment points.** Every game object - including the placed effects, lights and environment
  objects that make up most of a world - allocates room for 16 attachment points with its first,
  "Base". Upstream found that only clients use any past the base one. At 72 bytes each on x64,
  `1` saves 1,080 bytes a game object.
- **Area AABBs.** Each area allocates its collision AABB manager with room for 2,000 boxes, 136 bytes
  each on x64 - 272 KB an area. The server grows it by 200 whenever an area needs more; `100` is
  upstream's default.

Upstream's third memory setting, `DatabaseBufferCount`, capped CodeBase's buffer pool in the
campaign database. EE's 64-bit server has no CodeBase - its campaign database is SQLite, and it
migrates old CodeBase files the first time it opens them - so there is nothing to port.

### object_cache_bits

The engine finds an object from its id through a hash table with 4,096 buckets per half. A world
with ~184,000 objects has chains ~45 long, and on srv2 walking them was 65% of the main thread,
almost all of it at a few sites: the AI list loop, `GetAreaByGameObjectID`, and two walks over an
area's object list in `CNWSCreature::UpdateVisibleList`.

Upstream kept a second table of its own with 16M buckets. This keeps a direct-mapped cache instead
- 2^n entries of 8 bytes, 2 MB at the default 18 - in front of those sites, the inactive AI pass
(`UpdateStatePostProcess`, as upstream), and the 13 `Get*ByGameObjectID` functions. An entry holds
the object pointer and the id's high bits, so a hit is one read; a miss walks the chain exactly as
the engine does and remembers the result.

A table node's object is set once, when the node is created, so an entry is right until the
engine frees that node. Every removal from the table - `Delete`, both `DeleteAll` variants and the
inlined deletes elsewhere - returns the node to one dedicated pool through
`NWN2_MemoryPool::Free`, so that import is hooked and drops the freed id from the cache. Ids with
bit 31 set are never cached.

The AI list loop visits its list in order and every object it touches is a cache miss, so that
site also asks the processor for the entries a few places ahead. This changes no result.

Every other lookup in the server still walks the stock chain. The summary lines look like this
(numbers illustrative):

```
object cache, last 60 s: 3124800 lookups; 99.98% of existing ids from the cache, 512 walked and
cached; 40 not in the table, 12 OBJECT_INVALID, 0 uncacheable (bit 31); 37 evicted by the engine
freeing the node
object cache, last 60 s, not in the table by site: Get*ByGameObjectID +0x4FB610 40
object cache, last 60 s, ids not in the table: 3 distinct; most often 0x0001A2B3 x30, ...;
Get*ByGameObjectID callers +0x7A1234 x30, ...
object cache, last 60 s, last script started before each of those lookups: my_aura_hb x30
```

The lines after the first appear only when a lookup was for an id not in the table. They show which
site asked, the ids, for the `Get*ByGameObjectID` functions the calling code's offset in
`nwn2server64.exe`, and (with `discard_scripts_run` on) the script that had most recently started.

### lazy_item_ai

Stock, every item joins `CServerAIMaster`'s list when it is created, and costs a lookup every frame
for an AIUpdate that does nothing unless the item has effects to update. With this on, an item joins
the first time it gets an effect that needs updating. Item property and damage resistance effects
that are not temporary never expire and are not counted, as upstream. Items are never taken off
the list again, also as upstream.

It logs a line when its counts change, at most once every `stats_seconds` (numbers illustrative):

```
lazy item AI, since start: 13222 items created off the AI list, 41 joined it on their first
effect; AI list 8791 objects | 57 effects on items needed updates, 12904 did not
```

### ai_update_throttle

Caps how long one server frame spends walking `CServerAIMaster`'s object list, and carries the rest
over to the next frame. Every object is still updated, once per full sweep; players,
player-controlled creatures and anything in a conversation are never deferred.

The summary line shows whether it is doing anything (numbers illustrative):

```
last 60 s: 1342 frames, 44.7 ms apart on average, 61.2 ms at most; budget hit in 1290 | AI list
52113 objects; per frame 18402 processed, 33711 deferred, 3 exempt | full sweep every 2.8 frames
```

**It bounds frame time; on its own it does not lower CPU.** EE's main loop runs frames back to
back with only `Sleep(0)` between them, so shorter frames just mean more of them - and more frequent
network handling, client updates and player AIUpdates.

`long_frame_ms` (default 300, 0 for never) adds a line for any gap that long between frames:

```
long frame: 1359.9 ms between AI list starts. The thread ran for 31.2 ms of it (15.6 in the
kernel). The AI list walk took about 16 ms (8806 objects, 212 AIUpdates). 41 scripts started; the
longest stretch without one starting was 1224 ms, after 'my_sql_save'.
```

A thread that ran for a small part of the gap was kept off the processor or was waiting, on the
disk or on a call such as a database query; the script named is the one that was running through
the longest wait. The script counts need `discard_scripts_run`.

### discard_scripts_run

From Skywing's AuroraServerNWScript, not xp_bugfix. Stock, every script that runs appends its name
to a debug string in `CServerAIMaster`, cleared only before AI updates in areas with players. With
no players on it grows without limit, and every append copies the whole string, so an empty
server gets slower the longer it is up. AuroraServerNWScript replaces the callback with an empty
one; so does this. The only reader is a debug-only feedback message.

Upstream swaps the command implementer's vtable pointer for a copy; this replaces the one slot in
place.

### fast_client_lookup

Two upstream patches for servers with players on.

`GetClientObjectByObjectId` finds the player who owns an object id, and 236 places call it. Stock,
for every connected player it looks that player's object up in the object table, twice, to compare
an id the player already stores. This compares the two stored ids directly, as upstream. One
difference from stock, also as upstream: a player whose object is no longer in the table still
matches.

`HasFeat` called that function on every feat check, for NPCs too, to ask whether the owning player
has the expansion a feat came from. Upstream drops the check; EE ships every expansion.

### facing_precision

A creature's facing is sent to a client when the dot product of its facing and the last one sent
falls below this. Stock is 0.95, about 18 degrees; upstream's default 0.999 is about 2.5 and keeps
client and server in step after WASD movement, at the cost of more updates.

Upstream overwrites the constant. On x64 it is shared with unrelated code, so the three loads in
`ComputeUpdateRequired` are pointed at a value of the plugin's own.

### Changes from NWNX4

`XP_BUGFIX_SERVERAI_USES_POINTERS` stored object pointers in `CServerAIMaster`'s list in place of
ids, so the AI loop needed no lookup at all. It is not ported: the list's slots are 4 bytes and a
pointer is 8 on x64, so it cannot be done in place, and with the object cache the loop's lookup is
already a cache read and a node read - all a parallel pointer list would save, at the cost of hooking
every add, remove and reorder of the list.

For `ai_update_throttle`:

Upstream vetoed AIUpdate for each object once the time ran out, and sorted the list so skipped
objects went first next frame. Neither half carries over:

- The sort needs object pointers in the list and a per-object counter in engine padding, both of
  which come from other upstream patches. Stock, the list holds object ids.
- On 32-bit with upstream's object table, reaching an object was nearly free, so vetoing AIUpdate
  saved the time. Here the cost is the lookup itself - every iteration walks the engine's
  4,096-bucket object table before it can even ask whether the object's area is active.

So this version decides at the top of the loop, before the lookup, and keeps fairness with a
round-robin cursor instead of a sort. Exemptions are learned at the AIUpdate call itself, so a newly
arrived player or a newly started conversation is exempt from the first time the sweep reaches it.

The budget is measured with `QueryPerformanceCounter` over the AI list only. Upstream used
`GetTickCount` from the start of `UpdateState`, which ticks every ~15.6 ms - its 32 meant 32-47.
`GetTickCount64` is still read first, for every object: while it shows the budget cannot have run
out, the precise clock is not read at all.

Upstream's `__declspec(naked)` patches cannot be compiled on x64, so the trampolines are emitted as
machine code at runtime (`CodePatch.h`), one commented instruction per line. Everything is found by
byte pattern and verified byte for byte before anything is written, and the exemption offsets are
read out of the engine's own `GetIsPC` and `IsInConversation` rather than hardcoded.
