// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// tile_engine — Cesium3DTilesSelection::Tileset wrapper for Google
// Photorealistic 3D Tiles (ported from the M0 spike, spike/main.cpp).
// Owns the accessor / task processor / credit system / tileset; the caller
// owns the IPrepareRendererResources (TileRenderer) and the per-frame camera.
//
// Threading: update() must be called from ONE thread (the render thread) —
// that thread becomes cesium's "main thread" (prepareInMainThread / free are
// dispatched inside updateView).

#pragma once

#include <Cesium3DTilesSelection/ViewUpdateResult.h>

#include <glm/glm.hpp>

#include <memory>
#include <string>
#include <vector>

namespace Cesium3DTilesSelection {
class Tileset;
class IPrepareRendererResources;
} // namespace Cesium3DTilesSelection

namespace geo {
struct GeoCamera;
}

struct AttributionInfo
{
	// Frequency-sorted copyright strings (most-attributed first), HTML
	// stripped. Policy: display all of them + the Google logo (PRD §7.3).
	std::vector<std::string> credits;
	int tilesInFlight = 0;
	int renderTiles = 0;
	double residentMB = 0.0; // engine-side estimate (GPU bytes live in TileRenderer)
};

// Where the streamed world comes from.
enum class TileSource
{
	None,   // nothing streaming (no key and no bundled sample found)
	Google, // Google Photorealistic 3D Tiles (needs the user's key)
	Sample, // the bundled keyless Paris sample (local 3D Tiles, IGN open data)
};

class TileEngine
{
public:
	TileEngine();
	~TileEngine();

	// Key lookup (GOOGLE_MAPS_API_KEY env, else earthview.ini next to the
	// exe / repo root) + tileset creation. With a key it streams Google; with
	// none it opens the bundled Paris sample (earthviewSampleDir()) — and
	// EARTHVIEW_SAMPLE=1 picks the sample even when a key exists. Returns
	// false only when neither is available (then the app shows the key card).
	// `prepare` is non-owning; it must outlive this TileEngine.
	bool
	init(Cesium3DTilesSelection::IPrepareRendererResources *prepare);

	// Open the bundled sample regardless of the key. False if it is missing.
	bool
	initSample(Cesium3DTilesSelection::IPrepareRendererResources *prepare);

	TileSource
	source() const
	{
		return source_;
	}
	bool
	usingSample() const
	{
		return source_ == TileSource::Sample;
	}

	// Destroy the Tileset (free()s every live tile through the renderer, on
	// the calling thread). MUST run before TileRenderer::cleanup() and before
	// the VkDevice dies.
	void
	shutdown();

	bool
	hasKey() const
	{
		return !key_.empty();
	}

	// Network-validate a key by fetching root.json (HTTP 200 = good). BLOCKS the
	// calling (main) thread until the request resolves; errOut carries a
	// user-facing reason on failure. Call before accepting a pasted key so an
	// invalid one is rejected instead of silently failing to stream. Static-ish:
	// uses its own accessor, independent of init() state.
	bool
	probeKey(const std::string &key, std::string &errOut);

	// Once per frame from the render thread. One ViewState from the
	// center-eye camera (PRD §6.2): viewport = ONE view tile's pixels,
	// fovs = union across views. Both eyes draw the same selected set.
	const Cesium3DTilesSelection::ViewUpdateResult &
	update(const geo::GeoCamera &cam, double viewW, double viewH, double hfovRad, double vfovRad);

	// True once the selection carries actual render content (M0 fact 4:
	// empty queues alone fire before any mesh loads).
	bool
	hasRenderableContent() const
	{
		return lastRenderTiles_ > 0;
	}

	// Attribution feed, recomputed at most every `minIntervalFrames` calls
	// (HUD refreshes ~2 Hz; counting credits every frame is wasted work).
	const AttributionInfo &
	attribution();

private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
	bool
	createTileset(Cesium3DTilesSelection::IPrepareRendererResources *prepare,
	              const std::string &url,
	              bool injectKey);

	std::string key_;
	TileSource source_ = TileSource::None;
	int lastRenderTiles_ = 0;
	int frameCounter_ = 0;
	AttributionInfo attribution_;
};

// Key lookup helper (shared with the first-run entry card). Resolution order:
// GOOGLE_MAPS_API_KEY env → per-user app-support config → cwd earthview.ini.
std::string
earthviewGetApiKey();

// Per-user config path where the in-app key entry persists (created on demand;
// outside the repo and the .app bundle). macOS:
// ~/Library/Application Support/DisplayXR/EarthView/earthview.ini; Windows:
// %APPDATA%\DisplayXR\EarthView\earthview.ini; desktop Linux:
// $XDG_CONFIG_HOME/displayxr/earthview.ini (else ~/.config/displayxr/...).
std::string
earthviewKeyConfigPath();

// Persist `key` to the per-user config (mode 600 on POSIX). Returns false on
// IO error. A subsequent TileEngine::init() then picks it up. The key is the
// END USER's own — never the project's, never bundled. See docs/api-key.md.
bool
earthviewSaveApiKey(const std::string &key);

// Delete the per-user saved key (the app-support config) so nothing persists
// to the next launch. Returns true if removed or already absent. Dev stores
// (env / repo earthview.ini / .env.local) are untouched.
bool
earthviewClearApiKey();

// Directory holding the bundled sample's tileset.json, or "" if not found.
// EARTHVIEW_SAMPLE_DIR overrides; otherwise it looks beside the executable
// (paris_sample/), in a macOS bundle's Resources/, and in a Linux install's
// share/displayxr-earthview/.
std::string
earthviewSampleDir();

// Attribution for the bundled sample (Licence Ouverte 2.0 requires naming the
// source); shown on screen whenever the sample is.
extern const char *const kEarthviewSampleAttribution;

// `text` with any Map Tiles API key in it masked: the value of every `key=`
// query parameter, and any bare Google API key (`AIza` + 35 chars), become
// `REDACTED`. For anything that may be logged or shown that can carry a
// request URL: cesium-native and CesiumCurl put the full URL, query string
// and all, into their error messages and exceptions.
std::string
earthviewRedactKey(const std::string &text);
