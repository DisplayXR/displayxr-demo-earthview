// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// sample_offline_test — headless check that the keyless Paris sample needs no
// network, and that a keyed launch with Google unreachable falls back to it.
//
// No GPU, window, OpenXR runtime or key: TileEngine runs against a stub
// IPrepareRendererResources, and the test pumps update() with the sample's
// own framing until the selection holds render content.
//
//   1. keyless      — init() opens the sample, tiles render, and the engine
//                     made ZERO network requests (its sample session has no
//                     network accessor at all).
//   2. key, refused — a key is set but root.json points at a closed local
//                     port: update() switches to the sample, tiles render.
//   3. key, silent  — root.json points at a local socket that accepts and
//                     never answers: after the root timeout update() switches
//                     to the sample (skipped when loopback is unavailable).
//
// CI runs it with outbound networking removed (Linux: a fresh network
// namespace; macOS: sandbox-exec; Windows: a firewall block on this exe), so
// a regression that puts the network on the sample path fails here.
//
// Usage: earthview_sample_offline_test [paris_sample dir]
// With no argument the sample is found the way the installed app finds it
// (paris_sample/ next to the executable; the build copies it there).

#include "geo_math.h"
#include "tile_engine.h"

#include <Cesium3DTilesSelection/IPrepareRendererResources.h>
#include <Cesium3DTilesSelection/TileLoadResult.h>
#include <CesiumAsync/AsyncSystem.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;

// CI machines are slow and shared; this bounds a hang, it is not a target.
constexpr std::chrono::seconds kRenderDeadline{60};

class NullRenderer : public Cesium3DTilesSelection::IPrepareRendererResources
{
public:
	CesiumAsync::Future<Cesium3DTilesSelection::TileLoadResultAndRenderResources>
	prepareInLoadThread(const CesiumAsync::AsyncSystem &asyncSystem,
	                    Cesium3DTilesSelection::TileLoadResult &&result,
	                    const glm::dmat4 &,
	                    const std::any &) override
	{
		return asyncSystem.createResolvedFuture(
		    Cesium3DTilesSelection::TileLoadResultAndRenderResources{std::move(result), nullptr});
	}
	void *
	prepareInMainThread(Cesium3DTilesSelection::Tile &, void *) override
	{
		return nullptr;
	}
	void
	free(Cesium3DTilesSelection::Tile &, void *, void *) noexcept override
	{}
	void *
	prepareRasterInLoadThread(CesiumGltf::ImageAsset &, const std::any &) override
	{
		return nullptr;
	}
	void *
	prepareRasterInMainThread(CesiumRasterOverlays::RasterOverlayTile &, void *) override
	{
		return nullptr;
	}
	void
	freeRaster(const CesiumRasterOverlays::RasterOverlayTile &, void *, void *) noexcept override
	{}
	void
	attachRasterInMainThread(const Cesium3DTilesSelection::Tile &,
	                         int32_t,
	                         const CesiumRasterOverlays::RasterOverlayTile &,
	                         void *,
	                         const glm::dvec2 &,
	                         const glm::dvec2 &) override
	{}
	void
	detachRasterInMainThread(const Cesium3DTilesSelection::Tile &,
	                         int32_t,
	                         const CesiumRasterOverlays::RasterOverlayTile &,
	                         void *) noexcept override
	{}
};

void
setEnv(const char *name, const std::string &value)
{
#ifdef _WIN32
	_putenv_s(name, value.c_str());
#else
	if (value.empty()) {
		unsetenv(name);
	} else {
		setenv(name, value.c_str(), 1);
	}
#endif
}

int g_failures = 0;

void
check(bool ok, const char *what)
{
	std::printf("  %s %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok) {
		++g_failures;
	}
}

// Pump update() with the sample framing until the selection holds render
// content or the deadline passes. Returns seconds taken, or -1.
double
pumpUntilRendered(TileEngine &engine)
{
	const geo::GeoCamera cam = geo::cameraForBookmark(geo::sampleBookmark());
	const double fov = 60.0 * 3.14159265358979 / 180.0;
	const auto start = Clock::now();
	while (Clock::now() - start < kRenderDeadline) {
		engine.update(cam, 1280.0, 720.0, fov, fov * 720.0 / 1280.0);
		if (engine.hasRenderableContent() && engine.usingSample()) {
			return std::chrono::duration<double>(Clock::now() - start).count();
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	return -1.0;
}

// A loopback TCP listener that never accepts: a connect succeeds through the
// backlog and the HTTP request then waits forever, like a black-holed route.
struct SilentServer
{
#ifdef _WIN32
	SOCKET fd = INVALID_SOCKET;
	bool ok() const { return fd != INVALID_SOCKET; }
	void close() { if (ok()) { closesocket(fd); fd = INVALID_SOCKET; } }
#else
	int fd = -1;
	bool ok() const { return fd >= 0; }
	void close() { if (ok()) { ::close(fd); fd = -1; } }
#endif
	int port = 0;

	bool
	open()
	{
		fd = socket(AF_INET, SOCK_STREAM, 0);
		if (!ok()) {
			return false;
		}
		sockaddr_in a{};
		a.sin_family = AF_INET;
		a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		a.sin_port = 0;
		socklen_t len = sizeof(a);
		if (bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)) != 0 || listen(fd, 8) != 0 ||
		    getsockname(fd, reinterpret_cast<sockaddr *>(&a), &len) != 0) {
			close();
			return false;
		}
		port = ntohs(a.sin_port);
		return true;
	}
	~SilentServer() { close(); }
};

} // namespace

int
main(int argc, char **argv)
{
	if (argc >= 2 &&
	    !std::filesystem::is_regular_file(std::filesystem::path(argv[1]) / "tileset.json")) {
		std::fprintf(stderr, "usage: %s [paris_sample dir holding tileset.json]\n", argv[0]);
		return 2;
	}
#ifdef _WIN32
	WSADATA wsa;
	WSAStartup(MAKEWORD(2, 2), &wsa);
#endif

	// A launch with nothing saved: no env key, and the per-user config dirs
	// pointed at an empty directory so a developer's saved key is not found.
	const std::filesystem::path home =
	    std::filesystem::temp_directory_path() / "earthview_offline_test_home";
	std::filesystem::create_directories(home);
	setEnv("HOME", home.string());
	setEnv("APPDATA", home.string());
	setEnv("XDG_CONFIG_HOME", home.string());
	setEnv("GOOGLE_MAPS_API_KEY", "");
	setEnv("EARTHVIEW_SAMPLE", "");
	setEnv("EARTHVIEW_SAMPLE_DIR", argc >= 2 ? std::filesystem::absolute(argv[1]).string() : "");
	if (earthviewSampleDir().empty()) {
		std::fprintf(stderr, "FAIL: no Paris sample found (paris_sample/ beside the exe)\n");
		return 1;
	}
	std::printf("sample: %s\n", earthviewSampleDir().c_str());

	NullRenderer renderer;

	std::printf("[1] keyless launch opens the sample with no network\n");
	{
		TileEngine engine;
		check(earthviewGetApiKey().empty(), "no key is visible to the engine");
		const bool active = engine.init(&renderer);
		check(active && engine.usingSample(), "init() picks the bundled sample");
		check(engine.networkRequestCount() == 0, "init() made no network request");
		const double t = active ? pumpUntilRendered(engine) : -1.0;
		std::printf("  (sample tiles rendered after %.2f s)\n", t);
		check(t >= 0.0, "sample tiles reach render content");
		check(engine.networkRequestCount() == 0, "loading the sample made no network request");
		check(!engine.fellBackToSample(), "keyless is the sample by choice, not a fallback");
		engine.shutdown();
	}

	std::printf("[2] key set, Google refused: falls back to the sample\n");
	{
		setEnv("GOOGLE_MAPS_API_KEY", "offline-test-not-a-key");
		TileEngine engine;
		engine.setGoogleRootUrlForTest("http://127.0.0.1:9/root.json");
		const bool active = engine.init(&renderer);
		check(active && engine.source() == TileSource::Google, "init() starts the Google session");
		const double t = active ? pumpUntilRendered(engine) : -1.0;
		std::printf("  (fallback: \"%s\", sample rendered after %.2f s)\n",
		            engine.fallbackReason().c_str(), t);
		check(engine.fellBackToSample(), "update() switched to the sample");
		check(t >= 0.0, "sample tiles reach render content");
		engine.shutdown();
	}

	std::printf("[3] key set, Google silent: falls back after the root timeout\n");
	{
		SilentServer server;
		if (!server.open()) {
			std::printf("  SKIP no loopback listener here\n");
		} else {
			setEnv("GOOGLE_MAPS_API_KEY", "offline-test-not-a-key");
			TileEngine engine;
			engine.setGoogleRootUrlForTest("http://127.0.0.1:" + std::to_string(server.port) +
			                               "/root.json");
			engine.setGoogleRootTimeout(std::chrono::milliseconds(1500));
			const bool active = engine.init(&renderer);
			const double t = active ? pumpUntilRendered(engine) : -1.0;
			std::printf("  (fallback: \"%s\", sample rendered after %.2f s)\n",
			            engine.fallbackReason().c_str(), t);
			check(engine.fellBackToSample(), "update() switched to the sample");
			check(t >= 0.0, "sample tiles reach render content");
			// Reset the stuck connection so shutdown() is not left waiting on
			// the retired Google request.
			server.close();
			engine.shutdown();
		}
	}

	std::error_code ec;
	std::filesystem::remove_all(home, ec);
	std::printf("%s (%d failure%s)\n", g_failures ? "FAILED" : "OK", g_failures,
	            g_failures == 1 ? "" : "s");
	return g_failures ? 1 : 0;
}
