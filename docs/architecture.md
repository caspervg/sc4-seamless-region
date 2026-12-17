# Architecture

How the plugin is put together: the rules the code follows, the modules and their interfaces.
The design and the reverse engineering facts are in `docs/plan.md` and `docs/re-notes/`.

## Code rules

- **Game thread only.** All calls into the game (`cISC4*`, `cIGZ*`, renderer, camera)
  happen on the game thread. Worker threads only do pure CPU work (WebP encode and
  decode, file IO, image scaling) on data they own.
- **Only Windows 1.1.641.** All addresses live in `core/GameAddresses.hpp` and the
  `*Addresses.hpp` file of each module. If the game version is not 641, the plugin installs
  no hooks and turns itself off with a log line.
- **RE facts go in `docs/re-notes/<module>.md`**, with address, evidence and confidence.
- **Hooks.** `core/Hooking.hpp` (MinHook detours with a trampoline to the original)
  for function hooks, and `Patcher` from sc4-dll-utilities only for byte patches that
  `core/Hooking.hpp` can undo. Every hook can be removed at shutdown.
- **No silent failure.** A failure is logged once (not every frame) and the feature
  turns itself off cleanly.
- **Style.** C++23, `.clang-format` (namespace bodies indented, braces on their own line for
  namespaces, classes and functions). User-facing text (panel labels, help, tooltips) uses
  plain ASD-STE100 style English with no semicolons.
- **Logging.** `LOG_INFO`/`LOG_WARN`/`LOG_ERROR`/`LOG_DEBUG` from `utils/Logger.h`. Never
  log every frame.

## Performance rules

The game is a 32-bit process with a 2 to 4 GB address space and a single game thread.

- **No allocations per frame** in draw callbacks, input handlers or `OnIdle` paths. Reuse
  buffers. Reserve vectors once.
- **Draw only what is on screen.** Compute the visible tile range per neighbor from the
  viewport rectangle. Never loop over all tiles of a city per frame.
- **Static passes only for tiles.** Neighbor tiles are drawn in the static passes, so the
  game's backing store keeps them. Redraw comes from dirty rectangles, not from drawing
  every frame. The hover tint is the only per-frame neighbor draw.
- **Bounded memory.** The tile cache has a hard cap from settings (default 256 MB), and stops
  growing when the game has less than 640 MB of address space free. The decode queue and the
  encode queue are bounded. Back-pressure, never unbounded growth. See "Memory" below.
- **Bounded main-thread work.** Texture uploads per frame have a budget (default 16 tiles
  or 12 ms, whichever comes first). Capture readback is one block per frame at most: one
  draw and one read of the block of tiles that fits in the game window. Cutting the tiles
  out and handing them to the store can spread over the next ticks when the store queue is
  full. The capture runs with the game paused behind its progress, and the window still
  repaints between ticks.
- **Worker threads.** Up to three decode workers and up to 12 encode workers (two cores
  left free). Lower priority than the game thread. They stop cleanly at shutdown and at
  city shutdown.
- **No blocking the game thread** on IO, decode or encode. The exception is the batch
  render and the capture, which run while the game is paused behind a progress window,
  and still yield every frame so the window repaints.

### Memory

The large allocations of the plugin, worst case with 512 px tiles. Sizes are from the code,
not measured, unless the row says so.

| Owner | What | Worst case | Held |
|---|---|---|---|
| `render/TileCache` | Tile textures | `TileCacheMB` (256 MB), less below 640 MB free address space. SCD3D11 keeps textures in video memory only (its `cGDriver_Textures.cpp`). The built-in DirectX 7 driver is not checked | While a city is open |
| `render/TileCache` | Decode buffers | 16 x 1 MB | While a city is open |
| `capture/CityCapturer` | Block buffers and screen read | 96 MB (`CaptureMath::kMaxBlockPixels`: two block buffers and the driver's read buffer) | During a render |
| `store/TileStore` | Encode queue and buffer pool | 96 + 16 MB (`kQueueCapacity`, `kBufferPoolCapacity`), plus libwebp memory per encode | During a render. The pool until the next flush |
| `store/TileStore` | Encode workers | Up to 12 threads, 1 MB of stack address space each | Whole session |
| `store/TileStore` | Tile index of the region | About 45 bytes per tile file (estimate). Fairview, 29,000 files: about 1.3 MB | While a region is open |
| `overlay/MapOverlay` | Overlay textures | 32 MB (`OverlayMath::kTextureBudgetBytes`). WIC decodes the source image once | While the image is shown |
| `export/MapExport` | Export cache, buffers and tile flags | 64 MB (`MapExport::kMemoryCapBytes`) | During an export |

With an SC4RenderServices older than API 6, tile and overlay textures cost twice: the service
keeps a CPU copy of each one (`CreateTexture`). Both use `CreateTextureNoCopy` when it is there.

## Source layout

All paths are under `src/dll/`.

| Module | Files |
|---|---|
| Core | `core/GameAddresses.hpp`, `core/Hooking.*`, `core/GameAccess.*`, `core/IdleScheduler.*`, `core/Messages.hpp`, `core/Guard.hpp` |
| Region | `region/RegionIndex.*`, `region/RegionLayout.*` |
| View math | `view/ViewMath.*`, `view/CameraReader.*` |
| UI shell | `ui/SeamlessPanel.*`, `utils/Settings.*`, director |
| Tests | `tests/` |
| Switching | `switching/CitySwitcher.*` |
| Camera | `camera/CameraExtender.*` |
| Capture | `capture/SnapshotReader.*`, `capture/ModelLoadMonitor.*`, `capture/CityCapturer.*`, `capture/SeasonOverride.*` |
| Store | `store/TileStore.*`, `store/TileStoreModule.cpp`, `store/WebpCodec.*`, `store/Seasons.hpp` |
| Render | `render/TileCache.*`, `render/NeighborRenderer.*` |
| Interaction | `interaction/NeighborPicker.*` |
| Batch | `batch/RegionBatchRenderer.*` |
| Export | `export/HtmlMapExporter.*`, `export/MapExport.*` (also built into `src/tools/SC4RegionMap.exe`) |
| Overlay | `overlay/MapOverlay.*` |
| Remote commands | `remote/RemoteCommands.*` (see `docs/remote.md`) |

Every module class has the same lifecycle so the director can drive it:

```cpp
// Called once after PostAppInit when the game version is supported.
bool Initialize(const ModuleContext& ctx);
// Called once at PostAppShutdown. Removes hooks, stops threads.
void Shutdown();
// City lifecycle, from the director's message handler.
void OnCityInit();      // at kPostCityInit (0x26D31EC1). Posted: normally inside LoadCity, see below
void OnCityShutdown();  // at kPreCityShutdown (0x26D31EC2). Sent: runs inside CloseCity
// Draws this module's section of the panel. Called from ImGui, game thread.
void DrawPanelSection();
```

**Message timing.** The game sends PreCityShutdown (it runs inside CloseCity, while the city
and its view still exist) and posts PostCityInit and PostCityInitComplete. LoadCity pumps both
message queues at its end (`0x00455964`, 100 to 500 messages, at most 5 s), so the two posted
messages normally arrive **inside** LoadCity, inside a city switch task. On a busy queue the pump
stops early and they arrive on a later pump, after the switch task returned. Code must work
with both orders and rely on neither: "the switch is done" does not mean "OnCityInit has run", and OnCityInit can run while `CitySwitcher::IsBusy()`
is true. Until PostCityInit arrives, `GameAccess::City()` is the new city, but
`GameAccess::View3D()` and `RegionIndex::Current()` are null and every module is in its "no
city" state. Work that belongs to one city is dropped in OnCityShutdown. Evidence:
`docs/re-notes/switching.md`.

**Region view.** The region screen posts PostRegionInit (`0xCBB5BB45`) when it is created: at
game start, when the player leaves a city, and when the region changes. The director then reads
the region again without a current city (`RegionIndex::RefreshWithoutCity`) and points the store
at its renders folder, so the batch can start there. No module gets OnCityInit for it. The panel
and the batch window draw in the region view too (SC4RenderServices draws ImGui at every present
of `cGZGraphicSystem::Draw`).

**Exceptions.** No exception may leave a function that the game or SC4RenderServices calls
(draw pass callbacks, ImGui callbacks, input controls, message handlers, detours, thread
functions). Wrap the body in `Guarded` from `core/Guard.hpp`.

`ModuleContext` (in `core/GameAccess.hpp`) holds the service pointers: the ImGui service,
the draw service, the world draw service, the camera service, the settings, the idle
scheduler, the tile store, the region index, the camera reader and the other modules a
module needs (non-owning pointers). The director owns all modules and fills the context.

## Module interfaces

### core/GameAddresses.hpp

`constexpr uintptr_t` for every address in `docs/plan.md`, grouped by subsystem, plus the
struct offsets (camera control fields, renderer fields). One place, no magic numbers
elsewhere.

### core/Hooking

```cpp
namespace Hooking {
bool Initialize();   // MH_Initialize once
void Shutdown();     // disables and removes all hooks
template <typename Fn> class Detour {
public:
    bool Install(uintptr_t target, Fn replacement, const char* name);
    void Remove();
    Fn Original() const;
    bool Installed() const;
};
class BytePatch {   // restores the original bytes on Remove
public:
    bool Apply(uintptr_t address, std::span<const uint8_t> bytes, const char* name);
    void Remove();
};
}
```

### core/GameAccess

Thin, null-safe accessors: `cISC4App*`, `cISC4City*`, `cISC4Region*`,
`cISC4RegionalCity*` (current), `cISC4View3DWin*`, `cISC43DRender*`, the camera control
pointer (`cSC43DRender::GetCameraControl`), `cIGZGDriver*` (from the renderer or
`spGDriver` at `0x00b43ca4`), the current zoom and rotation. `IsSupportedGame()`.

### core/IdleScheduler

A `cIGZSystemService` registered with `cIGZFrameWork::AddToOnIdle` while it has work.

```cpp
class IdleScheduler {
public:
    using Task = std::function<void()>;
    void Post(Task task);                          // run once on the next idle tick
    uint32_t AddRecurring(std::function<bool()> step); // runs each tick until it returns false
    void Cancel(uint32_t id);
};
```

Posting must not allocate in steady state for recurring steps.

### core/Messages.hpp

The message IDs from `docs/plan.md` as named constants.

### region/RegionIndex

```cpp
struct CityInfo {
    int cellX, cellZ;      // region grid units
    int sizeX, sizeZ;      // 1, 2 or 4
    std::string name;      // UTF-8
    std::filesystem::path savePath; // empty if not founded
    std::string key;       // stable cache key: save file stem, sanitized
    bool founded;
    bool isCurrent;
};
class RegionIndex {
public:
    void Refresh();                         // from cISC4Region::GetAllCities
    void RefreshWithoutCity();              // the same in the region view: Current() stays null
    const std::vector<CityInfo>& Cities() const;
    const CityInfo* Current() const;
    const CityInfo* FindAtCell(int cellX, int cellZ) const;
    const CityInfo* FindAtWorld(float worldX, float worldZ) const; // world of current city
    std::filesystem::path RegionDirectory() const;
    // World offset of a city's origin relative to the current city's origin, in metres.
    cS3DVector3 OriginOffset(const CityInfo& city) const;
};
```

### view/ViewMath (pure, unit tested)

```cpp
struct ZoomInfo { int cellPixels; float pitchDeg; float pixelsPerMetre; };
const ZoomInfo& Zoom(int zoomIndex);   // 0..4 = zoom 1..5

// The orthographic projection for one zoom and rotation, as a linear map from world
// metres to "canvas pixels". Canvas pixels are the same for every city, so a neighbor's
// canvas is the current city's canvas shifted by its projected origin offset.
struct OrthoProjection {
    static OrthoProjection For(int zoomIndex, int rotation, float magnification = 1.0f);
    cS3DVector2 WorldToCanvas(const cS3DVector3& world) const;   // y down
    cS3DVector3 CanvasToGround(const cS3DVector2& canvas, float groundHeight) const;
};

// Tile grid on a canvas. Tile (0,0) starts at the floor of the projected city origin.
struct TileGrid { int tileSize; cS3DVector2 originCanvas; /* ... */ };
```

Must match the game's own camera exactly. The foundation checks it against values read
from the live camera in `CameraReader` and documents the formulas in
`docs/re-notes/viewmath.md`.

### view/CameraReader

Reads the live camera control each frame (cheap field reads, no allocation): zoom,
rotation, magnification, target, world units per pixel, viewport size, the view basis,
and the viewport pixel offset. Gives `WorldToScreen` and `ScreenToGround` that match
the game to within half a pixel, and the canvas-to-screen offset for the current frame.

### switching/CitySwitcher

```cpp
class CitySwitcher {
public:
    bool RequestSwitch(int cellX, int cellZ, bool allowWithoutSave = false); // queues it on the idle scheduler
    bool RequestOpen(int cellX, int cellZ);           // from the region view: load only
    bool RequestRegionView(bool allowWithoutSave = false); // save, then the region view
    bool IsBusy() const;
    std::string LastError() const;
    bool CanSaveCurrentCity() const;
};
```

The sequence and its traps are in `docs/plan.md` ("Switching"). RequestOpen runs the steps after
CloseCity (the target holder from `GetCity(x, z)`, its save path, `LoadCity`), the same call the
region screen makes (`cSC4WinRegionScreen::LaunchRegionalCity`). RequestRegionView runs the pump
and the save of a switch with the same save rule, then `RequestGoToRegionView(false)`. Diagnostics in the panel:
switch to the neighbor north, south, east or west of the current city.

### camera/CameraExtender

```cpp
class CameraExtender {
public:
    void SetBounds(const std::vector<cS3DVector2>& worldPolygonXZ); // empty = game default
    void SetClipRange(float extraMetres);
    void SetEdgeWallsHidden(uint32_t edgeMask); // bit 0..3 = city edge, per edge if possible
};
```

Diagnostics: free roam toggle (camera +0x148 flag), walls off toggle.

### capture/SnapshotReader

```cpp
class SnapshotReader {
public:
    bool Available();  // driver exposes 0xE69BFE2A
    // Copies a rectangle of the last drawn frame into rgba (w*h*4, top row first).
    bool Read(int x, int y, int w, int h, std::vector<uint8_t>& rgba);
};
```

### capture/CityCapturer

```cpp
struct CaptureRequest { int maxZoom = -1; /* zoom index 2..4, -1 = Settings::maxRenderZoom */ std::vector<int> rotations; };
struct CaptureProgress { int done, total; std::string phase; bool finished, failed; std::string error; };
class CityCapturer {
public:
    bool Start(const CaptureRequest& request);   // current city, runs over idle ticks
    void Cancel();
    bool IsRunning() const;
    CaptureProgress Progress() const;
    void SetOnFinished(std::function<void(bool ok)> callback);
};
```

Writes through `TileStore`. Restores the game state (zoom, rotation, camera target,
magnification, lighting, view filters, background, pause state) whether it succeeds, fails
or is cancelled.

One frame gives a block of tiles: as many whole 512 px tiles as the game window holds, at
least 1 x 1 and at most 4 x 4 (`CaptureMath::NextTileBlock`, unit tested). Per block: one view
move that puts the top left of the block on a whole screen pixel in the middle of the window
(`CaptureMath::TargetForCanvasAt`), one model wait, one draw and one read of the whole block.
The second pass over the other key color runs only when a tile of the block shows the first
key color, and only those tiles are composed. Tiles that do not touch the city outline are
never planned, so a block at the city edge can be part empty. A window smaller than a tile
gives blocks of one tile, read in parts. When the window size changes during a block, the
block is planned again for the new size. Progress, the time left and the store keep counting
tiles. Details: `docs/re-notes/capture.md`, Blocks.

**Transport layer** (`CaptureTransportLayer`, off by default, the "Transport layer" check box next
to "Render up to"). Each normal level is followed by a transport level of the same zoom, rotation
and grid: `PushView(0xF3)` once, pump, check the current data view (map view +0x9cc), draw the
tiles the normal pass wrote, with the same blocks and key colors and no model wait, `PopView(0xF3)`.
A push that does not take leaves the level out with a log line. A save pops the view at pre-save,
and the next block step pushes and checks again. Restore, cancel, failure and city close pop it
first. Progress and the time left count the transport tiles (an upper bound until the normal
level knows its tiles). Details: `docs/re-notes/transport-view.md`, sections 7 and 8.

### store/TileStore and store/WebpCodec

```cpp
struct TileKey { std::string cityKey; int rotation, zoom, tx, ty; };
struct CityRenderMeta {
    int formatVersion; int cellX, cellZ, sizeX, sizeZ; int tileSize;
    // Per rotation and zoom: canvas origin of tile (0,0), tile counts.
    struct Level { int rotation, zoom; float originX, originY; int tilesX, tilesY; float magnification = 1; };
    std::vector<Level> levels;
    int64_t saveFileTime; int64_t renderTime;
};
class TileStore {
public:
    void SetRegionDirectory(const std::filesystem::path& dir);
    std::optional<CityRenderMeta> LoadMeta(const std::string& cityKey) const;
    bool IsStale(const CityInfo& city) const;
    bool HasTile(const TileKey& key) const;   // cached directory index, no disk hit per call
    // Async: encode and write on the encode worker. Bounded queue, returns false when full.
    bool QueueWrite(const TileKey& key, std::vector<uint8_t>&& rgba, int w, int h);
    bool WriteMeta(const std::string& cityKey, const CityRenderMeta& meta); // atomic
    void Flush(); // blocks until the encode queue is empty (capture end only)
    std::filesystem::path TilePath(const TileKey& key) const;
};
namespace WebpCodec {
bool Encode(const uint8_t* rgba, int w, int h, int quality, std::vector<uint8_t>& out);
bool Decode(std::span<const uint8_t> data, std::vector<uint8_t>& rgba, int& w, int& h);
}
```

Layout: `<Region>/RegionRenders/<cityKey>/r<rot>z<zoom>/<tx>_<ty>.webp`, the transport layer in
`t<rot>z<zoom>/` (`TileKey::transport`), and `<Region>/RegionRenders/<cityKey>/meta.json`. Fully
transparent tiles are not written. meta.json levels have `"layer": "normal"` or `"transport"`
(`Level::transport`; a missing field is normal, an unknown layer is left out). The index, the scan
and `DeleteLevel` keep the two layers apart (one bit of the packed key). `CityMeta::ChooseLevel`
never picks a transport level, so neighbors, walls and the picker only see normal tiles.

### render/TileCache and render/NeighborRenderer

```cpp
class TileCache {
public:
    // Returns a ready texture or nullptr. Queues a decode if missing. Never blocks.
    const TileTexture* Acquire(const TileKey& key);
    void PumpUploads();          // game thread, within the per-frame budget
    void SetBudget(size_t bytes);
    void Clear();                // city change, device reset
    void SetOnTileReady(std::function<void(const TileKey&)> callback);
};
class NeighborRenderer {
public:
    void SetEnabled(bool enabled);
    void InvalidateAll();
};
```

The renderer draws back neighbors at the start of PreStatic and front neighbors at the
end of PostStatic (see "Draw order" in `docs/plan.md`), marks dirty rectangles when a
tile arrives. Per view it draws the level `CityMeta::ChooseLevel` picks: the level of that zoom,
else a level with the same pitch drawn larger (zoom 5 without zoom 5 tiles shows zoom 4 at 2x),
else nothing. See "Max render zoom" below.

### interaction/NeighborPicker

Hover and click on neighbors outside the current city. Hover tint in a dynamic pass and an
ImGui tooltip (name, size, render age, "Click to play this city"). Clicks inside the
current city and clicks while a game tool other than the default is active pass through
untouched. Click calls `CitySwitcher::RequestSwitch`, with a confirm step when the current
city cannot be saved.

### batch/RegionBatchRenderer

Renders every founded city in the region: switch, wait for `PostCityInitComplete`
(`0xEA8AE29A`) and model loading, capture, next. Skips cities whose render is newer than
their save unless forced. Keeps its queue in `<Region>/RegionRenders/batch.json` so it
resumes after a restart. Cancel at any point. Ends where it started.

It starts in a city or in the region view. In a city it renders that city first and ends there.
In the region view (`"regionView": true` in batch.json, absent in older files means false) it
opens the first city with `RequestOpen`, renders every city that needs it, and at the end (also
after a cancel) saves the last city and goes back with `RequestRegionView`. A city that does not
load sends the game to the region view: that city fails and the next one opens from there. The
offer to continue a run comes at the next city load or region view.

### export/HtmlMapExporter

```cpp
class HtmlMapExporter {
public:
    bool Start();           // false when an export, a city render or a region render runs
    void Cancel();
    bool IsRunning() const;
    float Progress() const; // 0..1
};
namespace MapExport {       // export/MapExport.hpp, no game calls, tested end to end
Result Run(const Request& request, Progress& progress, const std::atomic<int>& stop);
std::string BuildPage(const Page& page);
}
```

Builds one browsable map of the whole region from the tiles of one source zoom (3, 4 or 5) and
one rotation (0 to 3), both chosen in the panel (`--zoom` and `--rotation` in `SC4RegionMap.exe`).
One rotation per export. Output in `<Region>/RegionRenders/map/`: `index.html`,
`tiles/<z>/<x>/<y>.webp` and, when cities have transport levels at the source zoom and rotation,
`tiles-transport/<z>/<x>/<y>.webp`.

- **Transport layer.** `Request::transport` (the "Transport view" check box, on by default,
  `--transport`/`--no-transport` in the tool). A transport level counts only on the grid of the
  normal level it belongs to. The second pyramid uses the same canvas, placement, order and
  compositing as the first. Cities without transport tiles are empty in it. The tile flags are
  made again per layer, so memory stays the same. `Result::transportCities` tells how many
  cities it has.

- **Source.** `Request::sourceZoom`, by default (-1) `MapMath::ChooseSourceZoom`: the highest
  zoom from 3 to 5 that every city with a render in the rotation has, else the one most cities
  have. Cities with a render but without that zoom are left out and named in the result message.
  Only levels drawn 1:1 count (`CityMeta::LevelScale` 1: no resampling on the canvas). The optional meta field `groundHeight` (the middle of the terrain
  height range, written by the capture) places the city outline. Older metas use 250 m.
- **Canvas** (`export/MapMath.hpp`, pure). The first rendered city is the reference. Every
  city's tile (0,0) goes through `NeighborMath::PlaceLevel` relative to the reference base
  corner, so the map shows the region exactly as the game draws the neighbors around the
  reference city. Unit tested against the neighbor renderer's math.
- **Base level.** 256 px output tiles (Leaflet zoom `maxZoom`, the canvas at 1:1). Each tile
  composites the overlapping city tiles back to front between cities
  (`NeighborMath::SortBackToFront` around the reference) with alpha, premultiplied. Fully
  transparent tiles are not written. Decoded city tiles go through a `TileLru` (MapCacheMB).
  Tiles are made row by row in strips 8 tiles wide, so a city tile is decoded about 1.2 times.
- **Pyramid.** Each lower zoom halves the zoom above it (2x2 box filter on premultiplied
  alpha), read back from the tiles just written, down to zoom 0 (one tile). Lossy WebP with
  alpha through `WebpCodec` at MapQuality.
- **Memory.** Everything the export holds stays under 64 MB (`MapExport::kMemoryCapBytes`):
  the cache, a few MB of buffers and two bytes per output tile for the tile flags. From zoom 5
  the canvas has 4 times the tiles of zoom 4: a 16 km square region is about 620 x 440 base
  tiles, under 1 MB of flags, so the cap holds. Disk and time grow 4 times. The export estimates
  the size from the city tile files (4/3 of their bytes) once it has read the cities, shows it in
  the panel and the tool, and warns above 1 GB (`kLargeMapBytes`).
- **Page.** One file. Leaflet 1.9.4 from cdnjs with SRI (sha384 of `leaflet.js` and
  `leaflet.css`, checked against the downloaded files, whose sha512 matches the cdnjs API), no
  plugin. `L.CRS.Simple`, `maxNativeZoom` = `maxZoom`, MapUpscaleLevels zoom levels above it,
  `maxBounds` around the canvas, zoom steps of 0.25. Opens exactly fitted to the ground of the
  cities (their outlines) with a 16 px margin. City outlines are invisible polygons with a hover highlight and click to zoom. City
  names show as labels when the city is at least 180 px wide on the screen, else as a hover
  tooltip. Own small controls: city search (input with a datalist), full screen (Fullscreen API
  on the map box), an overview map (a second `L.map` with the same tiles and a frame of the view,
  click to move). The position is in the address (`#zoom/x/y` in map pixels, `/transport` for the
  transport view, `history.replaceState`), and a changed address moves the map. With transport
  tiles a layer switch (`L.control.layers`, two base layers). Names go in with `textContent` and
  option values, the inline JSON has `<` escaped. Relative URLs only, so the page works from
  `file://` and from any web folder. It needs the internet for Leaflet.
- **Threading.** `Start` snapshots the renders folder, region name, cities and settings on the
  game thread and starts one worker thread below normal priority. The game thread only reads
  progress (atomics) and cancels. The export does not read the city, so it goes on across a
  city switch. It stops at Cancel and at app shutdown (joined in `Shutdown`).
- **Output swap.** Everything is written to `map.tmp`. At the end `map` becomes `map.old`,
  `map.tmp` becomes `map`, `map.old` is deleted. A cancel or a failure deletes `map.tmp` and
  leaves the old map. At app shutdown `map.tmp` stays and the next export deletes it.
- **Refused** while a city render or a region render runs (the panel says why). A render that
  is started during an export can replace tiles the export reads: the map then mixes the old
  and the new render of that city. Nothing breaks.

### overlay/MapOverlay

A user image (PNG or JPG) shown on the ground of the current city as a planning guide:
position, size, rotation and opacity set in the panel, saved per city in
`<Region>/RegionRenders/overlays/<cityKey>.json`. Drawn draped on the terrain with a mesh
that follows the terrain heights, rebuilt only when the overlay or the terrain changes.
Large images are split into power-of-two tiles of at most 2048 px.

### Max render zoom

`MaxRenderZoom` (INI and the "Render up to" choice in the Capture and Batch panels, 3, 4 or 5,
default 4) sets the highest zoom a render makes. Each zoom has its own pitch (30, 35, 40, 45, 45
degrees), so only zoom 4 can stand in for zoom 5 (same pitch, exactly 2x).

- **Capture** renders zoom 1 up to the max for every rotation. Higher levels of an earlier render
  stay while the city was not saved since, else they are deleted at the end
  (`docs/re-notes/capture.md`, "Which zooms").
- **Batch**: a city is up to date only when its render is not stale and its `meta.json` has every
  level up to the max (`CityMeta::NeedsRender`). Raising the max makes every city need a render.
  With `CaptureTransportLayer` on, every transport level up to the max is needed too.
- **Levels a render does not make** (`CityMeta::LevelsToDrop`): levels above the max, and
  transport levels when the option is off, stay while the city was not saved since, else the
  final meta.json leaves them out and their tiles are deleted.
- **Neighbors, walls and tint** use `CityMeta::ChooseLevel` per view (rotation and zoom). The
  camera module hides an edge wall only in the views where the neighbor across it is drawn, so
  with max zoom 3 the walls stay at zoom 4 and 5. The hover tint uses the front style only where
  the neighbor is drawn.
- **meta.json** levels have an optional `magnification` (1 now, older files read as 1). The scale
  of a level is `cellPixels(view) / (cellPixels(level) * magnification)`, so a later reduced
  detail zoom 4 fits without a format change.
- **Cost of zoom 5** for a large city (4096 m, about 700 m of height range): a zoom 5 level has
  about 73 x 59 tiles in the grid, about 2,400 of them touch the city, about 9,500 for the four
  rotations. Zooms 1 to 4 together have about 3,100. So a render up to zoom 5 takes and stores
  about 4 times what a render up to zoom 4 does: about 800 MB instead of 200 MB. The key packing
  (16 bits per tile column and row) and the store index cope with that.
- **Tile cache**: unchanged at `TileCacheMB` (256 MB, 256 tiles of 512 px). Zoom 5
  tiles are drawn 1:1, so a screen needs as many of them as of zoom 4 tiles at zoom 4 (at
  1920 x 1080 at most 5 x 4 per level). The cache works per screen, not per city.

## Gaps in sc4-render-services (upstream candidates)

The modules work around these. Each one is a change in sc4-render-services that would remove
code or memory here.

| Gap | Where it hurts | Workaround now | Wanted |
|---|---|---|---|
| **Textures only inside the ImGui frame.** `GetTextureID` makes the driver texture only while `inFrame_` is set | Tile cache and overlay cannot upload in a draw pass or an idle tick | Uploads go through `QueueRender`, one frame later | Driver texture creation from any game thread call |
| **Non power-of-two padding.** The built-in DirectX driver pads such textures, and only the ImGui renderer knows the padding | Tiles and overlay pieces must be a power of two. The overlay adds its own padding and border | Tiles of another size are refused | The real texture size or the UV scale from the service |
| **Per-pass vector allocation in DrawService.** `DrawService::OnPassHook` copies the callback list into a new `std::vector` on every pass of every frame | Breaks the "no allocation per frame" rule for every plugin that uses the draw service | None | A reused buffer or a snapshot that is only rebuilt when the list changes |
| **No state getters.** The draw service sets render state but cannot read it | The neighbor renderer reads the packed state, the stage 0 texture, wrap, filter, depth offset and fog from raw `SC4DrawContext` offsets to put them back (`render/RenderAddresses.hpp`) | Raw offsets, version checked | Getters, or a push and pop of the state |
| **No public invalidate-rect.** No call marks a rectangle of the static view dirty | The neighbor renderer calls `cSC43DRender::AddDirtyRectangle` (`0x007c9540`) by address | Raw address, version checked | `InvalidateStaticRect(left, top, right, bottom)` on the draw service |
| **SCD3D11 device removal.** After a device removal the textures come back blank and `GetDeviceGeneration()` does not change | Neighbor tiles and the overlay stay blank until the next city load or "Reload all tiles" | None | A generation change on device removal |
| **No textured draw before the terrain**. `WorldDraw` ignores `begin = true` | Back neighbors cannot use the world draw service | The neighbor renderer draws through the draw context itself in the begin callback of PreStatic | A world draw layer at the start of a pass |
| **No camera bounds and clip plane service** | The camera module hooks two camera functions and writes camera fields | Detours, version checked | A service for scroll bounds, clip planes and free roam |
