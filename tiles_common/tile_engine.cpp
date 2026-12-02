// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0

#include "tile_engine.h"
#include "geo_math.h"

#include <Cesium3DTilesContent/registerAllTileContentTypes.h>
#include <Cesium3DTilesSelection/Tileset.h>
#include <Cesium3DTilesSelection/TilesetExternals.h>
#include <Cesium3DTilesSelection/ViewState.h>
#include <CesiumAsync/AsyncSystem.h>
#include <CesiumAsync/IAssetAccessor.h>
#include <CesiumAsync/IAssetRequest.h>
#include <CesiumAsync/IAssetResponse.h>
#include <CesiumAsync/ITaskProcessor.h>
#include <CesiumCurl/CurlAssetAccessor.h>
#include <CesiumGeospatial/Ellipsoid.h>
#include <CesiumUtility/CreditSystem.h>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <regex>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

namespace {

// SSE knob: cesium default 16, tightened ~0.9× so the center-eye selection
// is conservative for both eyes (PRD §6.2).
constexpr double kMaxScreenSpaceError = 16.0 * 0.9;
// cesium's built-in per-updateView budget for prepareInMainThread work (ms) —
// this is what amortizes our GPU uploads across frames; do not hand-roll.
constexpr double kMainThreadLoadingTimeLimitMs = 5.0;
// Attribution recount cadence (frames). HUD refreshes ~2 Hz anyway.
constexpr int kAttributionEveryNFrames = 30;

// How long shutdown() keeps pumping main-thread tasks while the Tileset's
// in-flight loads finish (getAsyncDestructionCompleteEvent). Proposed default
// (#85): long enough for a normal drain, short enough that a stalled request
// cannot hang app exit. Past it, teardown proceeds and logs once.
constexpr std::chrono::milliseconds kShutdownDrainTimeout{2000};

// Worker count for the tile pool: leave one core for the render thread, but
// never fewer than two so one slow task cannot serialise all loading.
unsigned
tileWorkerThreadCount()
{
	const unsigned hw = std::thread::hardware_concurrency();
	return hw > 3 ? hw - 1 : 2;
}

// Fixed-size worker pool behind cesium's ITaskProcessor (#85). It replaces a
// thread-per-task processor that detached one std::thread per cesium task with
// no cap, so tile bursts could spawn hundreds of threads and nothing could wait
// for them at shutdown.
//
// The owner calls stop() explicitly from its own thread: stop() lets the
// workers drain the queue, then joins them. A task submitted while the pool is
// stopped runs inline on the submitting thread rather than being dropped, so a
// promise somebody awaits is never orphaned. start() makes the pool reusable
// (TileEngine::init re-creates the Tileset after shutdown()).
class WorkerPool : public CesiumAsync::ITaskProcessor
{
public:
	explicit WorkerPool(unsigned threadCount) : threadCount_(threadCount)
	{
		start();
	}

	~WorkerPool() override
	{
		stop();
	}

	void
	startTask(std::function<void()> f) override
	{
		{
			std::lock_guard<std::mutex> lock(mutex_);
			if (running_) {
				queue_.push_back(std::move(f));
				cv_.notify_one();
				return;
			}
		}
		f();
	}

	void
	start()
	{
		std::lock_guard<std::mutex> control(controlMutex_);
		{
			std::lock_guard<std::mutex> lock(mutex_);
			if (running_) {
				return;
			}
			running_ = true;
		}
		for (unsigned i = 0; i < threadCount_; ++i) {
			workers_.emplace_back([this] { run(); });
		}
	}

	void
	stop()
	{
		std::lock_guard<std::mutex> control(controlMutex_);
		{
			std::lock_guard<std::mutex> lock(mutex_);
			if (!running_) {
				return;
			}
			running_ = false;
		}
		cv_.notify_all();
		for (std::thread &t : workers_) {
			// Only reachable if the last reference is dropped on a worker
			// without an explicit stop(); joining self would throw.
			if (t.get_id() == std::this_thread::get_id()) {
				t.detach();
			} else {
				t.join();
			}
		}
		workers_.clear();
	}

private:
	void
	run()
	{
		for (;;) {
			std::function<void()> task;
			{
				std::unique_lock<std::mutex> lock(mutex_);
				cv_.wait(lock, [this] { return !running_ || !queue_.empty(); });
				if (queue_.empty()) {
					return; // stopped and drained
				}
				task = std::move(queue_.front());
				queue_.pop_front();
			}
			task();
		}
	}

	const unsigned threadCount_;
	std::mutex controlMutex_; // serialises start()/stop()
	std::mutex mutex_;        // guards running_ + queue_
	std::condition_variable cv_;
	std::deque<std::function<void()>> queue_;
	std::vector<std::thread> workers_;
	bool running_ = false;
};

// cesium-native propagates the root URL's `key` query param to every child
// request for Google P3DT (M0 fact 3), so a bare CurlAssetAccessor is
// sufficient. This decorator is a belt-and-suspenders safeguard only.
class KeyInjectingAccessor : public CesiumAsync::IAssetAccessor
{
public:
	KeyInjectingAccessor(std::shared_ptr<CesiumAsync::IAssetAccessor> inner, std::string key)
	    : _inner(std::move(inner)), _key(std::move(key))
	{
	}

	CesiumAsync::Future<std::shared_ptr<CesiumAsync::IAssetRequest>>
	get(const CesiumAsync::AsyncSystem &asyncSystem, const std::string &url,
	    const std::vector<THeader> &headers = {}) override
	{
		return _inner->get(asyncSystem, withKey(url), headers);
	}

	CesiumAsync::Future<std::shared_ptr<CesiumAsync::IAssetRequest>>
	request(const CesiumAsync::AsyncSystem &asyncSystem, const std::string &verb,
	        const std::string &url, const std::vector<THeader> &headers = {},
	        const std::span<const std::byte> &payload = {}) override
	{
		return _inner->request(asyncSystem, verb, withKey(url), headers, payload);
	}

	void
	tick() noexcept override
	{
		_inner->tick();
	}

private:
	std::string
	withKey(const std::string &url) const
	{
		if (url.find("tile.googleapis.com") == std::string::npos ||
		    url.find("key=") != std::string::npos) {
			return url;
		}
		return url + (url.find('?') == std::string::npos ? "?key=" : "&key=") + _key;
	}

	std::shared_ptr<CesiumAsync::IAssetAccessor> _inner;
	std::string _key;
};

// Serves `file://` URLs from disk (the bundled sample) and forwards every
// other URL to the network accessor. Done here rather than relying on libcurl's
// file:// support, which differs between the desktop and Android curl builds.
//
// `inner` is null for the bundled sample: that session has NO network accessor
// at all, so a non-file URL (there should be none) fails at once instead of
// waiting on a socket. Every non-file request is counted in `netRequests`,
// which the offline test asserts stays at zero for the sample.
class FileOrNetworkAccessor : public CesiumAsync::IAssetAccessor
{
public:
	FileOrNetworkAccessor(std::shared_ptr<CesiumAsync::IAssetAccessor> inner,
	                      std::shared_ptr<std::atomic<uint64_t>> netRequests)
	    : _inner(std::move(inner)), _netRequests(std::move(netRequests))
	{
	}

	CesiumAsync::Future<std::shared_ptr<CesiumAsync::IAssetRequest>>
	get(const CesiumAsync::AsyncSystem &asyncSystem, const std::string &url,
	    const std::vector<THeader> &headers = {}) override
	{
		if (url.rfind("file://", 0) != 0) {
			_netRequests->fetch_add(1, std::memory_order_relaxed);
			if (!_inner) {
				return asyncSystem.createResolvedFuture<std::shared_ptr<CesiumAsync::IAssetRequest>>(
				    std::make_shared<FailedRequest>(url));
			}
			return _inner->get(asyncSystem, url, headers);
		}
		return asyncSystem.runInWorkerThread([url]() -> std::shared_ptr<CesiumAsync::IAssetRequest> {
			return std::make_shared<FileRequest>(url);
		});
	}

	CesiumAsync::Future<std::shared_ptr<CesiumAsync::IAssetRequest>>
	request(const CesiumAsync::AsyncSystem &asyncSystem, const std::string &verb,
	        const std::string &url, const std::vector<THeader> &headers = {},
	        const std::span<const std::byte> &payload = {}) override
	{
		if (url.rfind("file://", 0) == 0 && verb == "GET") {
			return get(asyncSystem, url, headers);
		}
		_netRequests->fetch_add(1, std::memory_order_relaxed);
		if (!_inner) {
			return asyncSystem.createResolvedFuture<std::shared_ptr<CesiumAsync::IAssetRequest>>(
			    std::make_shared<FailedRequest>(url));
		}
		return _inner->request(asyncSystem, verb, url, headers, payload);
	}

	void
	tick() noexcept override
	{
		if (_inner) {
			_inner->tick();
		}
	}

private:
	class FileResponse : public CesiumAsync::IAssetResponse
	{
	public:
		uint16_t statusCode() const override { return status; }
		std::string contentType() const override { return {}; }
		const CesiumAsync::HttpHeaders &headers() const override { return hdrs; }
		std::span<const std::byte> data() const override { return {bytes.data(), bytes.size()}; }

		uint16_t status = 404;
		CesiumAsync::HttpHeaders hdrs;
		std::vector<std::byte> bytes;
	};

	class FileRequest : public CesiumAsync::IAssetRequest
	{
	public:
		explicit FileRequest(std::string url) : _url(std::move(url))
		{
			std::ifstream f(pathFromFileUrl(_url), std::ios::binary);
			if (f) {
				f.seekg(0, std::ios::end);
				const std::streamoff n = f.tellg();
				f.seekg(0, std::ios::beg);
				if (n >= 0) {
					_resp.bytes.resize((size_t)n);
					if (f.read(reinterpret_cast<char *>(_resp.bytes.data()), n)) {
						_resp.status = 200;
					} else {
						_resp.bytes.clear();
					}
				}
			}
		}
		const std::string &method() const override { return _method; }
		const std::string &url() const override { return _url; }
		const CesiumAsync::HttpHeaders &headers() const override { return _hdrs; }
		const CesiumAsync::IAssetResponse *response() const override { return &_resp; }

	private:
		std::string _method = "GET";
		std::string _url;
		CesiumAsync::HttpHeaders _hdrs;
		FileResponse _resp;
	};

	// A request that never left the process (no network accessor): no
	// response, which cesium reports as a load error.
	class FailedRequest : public CesiumAsync::IAssetRequest
	{
	public:
		explicit FailedRequest(std::string url) : _url(std::move(url)) {}
		const std::string &method() const override { return _method; }
		const std::string &url() const override { return _url; }
		const CesiumAsync::HttpHeaders &headers() const override { return _hdrs; }
		const CesiumAsync::IAssetResponse *response() const override { return nullptr; }

	private:
		std::string _method = "GET";
		std::string _url;
		CesiumAsync::HttpHeaders _hdrs;
	};

	static std::string
	pathFromFileUrl(const std::string &url)
	{
		std::string p = url.substr(7); // strip "file://"
		if (size_t q = p.find_first_of("?#"); q != std::string::npos) {
			p.resize(q);
		}
		std::string out;
		out.reserve(p.size());
		for (size_t i = 0; i < p.size(); ++i) {
			if (p[i] == '%' && i + 2 < p.size() && std::isxdigit((unsigned char)p[i + 1]) &&
			    std::isxdigit((unsigned char)p[i + 2])) {
				out.push_back((char)std::stoi(p.substr(i + 1, 2), nullptr, 16));
				i += 2;
			} else {
				out.push_back(p[i]);
			}
		}
#ifdef _WIN32
		// file:///C:/dir → C:/dir
		if (out.size() > 2 && out[0] == '/' && out[2] == ':') {
			out.erase(0, 1);
		}
#endif
		return out;
	}

	std::shared_ptr<CesiumAsync::IAssetAccessor> _inner;
	std::shared_ptr<std::atomic<uint64_t>> _netRequests;
};

// Absolute path → file:// URL (forward slashes, spaces etc. percent-encoded).
std::string
fileUrlFromPath(const std::filesystem::path &p)
{
	std::string s = p.generic_string();
	std::string out = "file://";
	if (!s.empty() && s[0] != '/') {
		out += '/'; // Windows drive path
	}
	static const char *hex = "0123456789ABCDEF";
	for (unsigned char c : s) {
		if (std::isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~' ||
		    c == ':') {
			out.push_back((char)c);
		} else {
			out.push_back('%');
			out.push_back(hex[c >> 4]);
			out.push_back(hex[c & 15]);
		}
	}
	return out;
}

std::filesystem::path
executableDir()
{
#if defined(_WIN32)
	wchar_t buf[MAX_PATH * 4] = {0};
	DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
	if (n == 0) {
		return {};
	}
	return std::filesystem::path(buf).parent_path();
#elif defined(__APPLE__)
	char buf[4096];
	uint32_t size = sizeof(buf);
	if (_NSGetExecutablePath(buf, &size) != 0) {
		return {};
	}
	std::error_code ec;
	auto p = std::filesystem::canonical(buf, ec);
	return ec ? std::filesystem::path(buf).parent_path() : p.parent_path();
#elif defined(__linux__) && !defined(__ANDROID__)
	std::error_code ec;
	auto p = std::filesystem::read_symlink("/proc/self/exe", ec);
	return ec ? std::filesystem::path() : p.parent_path();
#else
	return {};
#endif
}

std::string
stripHtml(const std::string &html)
{
	static const std::regex tags("<[^>]*>");
	return std::regex_replace(html, tags, "");
}

// CesiumCurl options for the platform. On Android the statically-linked
// curl/OpenSSL has no default CA bundle and CURLSSLOPT_NATIVE_CA (used by the
// desktop legs) is a no-op with OpenSSL, so every HTTPS tile fetch fails cert
// verification → zero tiles. Point CURLOPT_CAPATH at Android's system CA store
// (OpenSSL-hashed dir). Desktop keeps the default (native CA store).
CesiumCurl::CurlAssetAccessorOptions
curlOptions()
{
	CesiumCurl::CurlAssetAccessorOptions opts;
#ifdef __ANDROID__
	// Prefer a CAINFO bundle the app built from the device's certs (the system
	// cacerts dir is hashed in the old OpenSSL-1.0 format, so CAPATH fails with
	// cesium's OpenSSL 3.x). Fall back to CAPATH if the bundle is unavailable.
	if (const char *ca = std::getenv("EARTHVIEW_CA_BUNDLE"); ca != nullptr && *ca != '\0') {
		opts.certificateFile = ca;
	} else {
		opts.certificatePath = "/system/etc/security/cacerts";
	}
#endif
	return opts;
}

} // namespace

namespace {
// Parse a `key=...` line from an ini file. Returns "" if absent/unreadable.
std::string
readKeyFromIni(const std::string &path)
{
	std::ifstream f(path);
	std::string line;
	while (std::getline(f, line)) {
		if (line.rfind("key=", 0) == 0 && line.size() > 4) {
			std::string key = line.substr(4);
			while (!key.empty() &&
			       (key.back() == '\r' || key.back() == ' ' || key.back() == '\n')) {
				key.pop_back();
			}
			return key;
		}
	}
	return {};
}
} // namespace

std::string
earthviewKeyConfigPath()
{
#ifdef _WIN32
	const char *base = std::getenv("APPDATA");
	std::string dir = (base && *base) ? base : ".";
	return dir + "\\DisplayXR\\EarthView\\earthview.ini";
#elif defined(__linux__) && !defined(__ANDROID__)
	// XDG Base Directory: $XDG_CONFIG_HOME, else ~/.config. The spec says a
	// relative $XDG_CONFIG_HOME is invalid and must be ignored.
	std::string base;
	if (const char *xdg = std::getenv("XDG_CONFIG_HOME"); xdg && xdg[0] == '/') {
		base = xdg;
	} else {
		const char *home = std::getenv("HOME");
		base = std::string((home && *home) ? home : ".") + "/.config";
	}
	return base + "/displayxr/earthview.ini";
#else
	const char *home = std::getenv("HOME");
	std::string dir = (home && *home) ? home : ".";
	return dir + "/Library/Application Support/DisplayXR/EarthView/earthview.ini";
#endif
}

std::string
earthviewGetApiKey()
{
	// Resolution order (never a baked-in default): env override → per-user
	// app-support config (where in-app entry persists) → cwd earthview.ini
	// (dev convenience). See docs/api-key.md.
	if (const char *env = std::getenv("GOOGLE_MAPS_API_KEY"); env && *env) {
		return env;
	}
	if (std::string k = readKeyFromIni(earthviewKeyConfigPath()); !k.empty()) {
		return k;
	}
	for (const char *path : {"earthview.ini", "../earthview.ini", "../../earthview.ini"}) {
		if (std::string k = readKeyFromIni(path); !k.empty()) {
			return k;
		}
	}
	return {};
}

bool
earthviewSaveApiKey(const std::string &key)
{
	const std::string path = earthviewKeyConfigPath();
	std::error_code ec;
	std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
	const std::string line = "key=" + key + "\n";
#ifndef _WIN32
	// Per-user secret: rw------- (the user's OWN key, not the project's).
	// Created 0600 up front (no umask-default window where it is readable),
	// and fchmod'd in case an older file already existed with wider bits.
	int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, S_IRUSR | S_IWUSR);
	if (fd < 0) {
		return false;
	}
	bool ok = fchmod(fd, S_IRUSR | S_IWUSR) == 0;
	ok = ok && ::write(fd, line.data(), line.size()) == (ssize_t)line.size();
	ok = (::close(fd) == 0) && ok;
	return ok;
#else
	std::ofstream f(path, std::ios::trunc);
	if (!f) {
		return false;
	}
	f << line;
	f.close();
	return f.good();
#endif
}

bool
earthviewClearApiKey()
{
	// Delete the per-user saved key so nothing persists to the next launch
	// ("leave a clean box after use"). Returns true if removed or already
	// absent. Does NOT touch dev stores (env / repo earthview.ini / .env.local).
	std::error_code ec;
	std::filesystem::remove(earthviewKeyConfigPath(), ec);
	return !ec;
}

std::string
earthviewRedactKey(const std::string &text)
{
	if (text.find("key=") == std::string::npos && text.find("AIza") == std::string::npos) {
		return text;
	}
	const auto isValueEnd = [](char c) {
		return c == '&' || c == '#' || c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
		       c == '`' || c == '\'' || c == '"' || c == '<' || c == '>' || c == ')';
	};
	std::string out;
	out.reserve(text.size());
	for (size_t i = 0; i < text.size();) {
		if (text.compare(i, 4, "key=") == 0) {
			out += "key=REDACTED";
			i += 4;
			while (i < text.size() && !isValueEnd(text[i])) {
				++i;
			}
			continue;
		}
		if (text.compare(i, 4, "AIza") == 0) {
			out += "REDACTED";
			i += 4;
			while (i < text.size() && (std::isalnum((unsigned char)text[i]) || text[i] == '-' ||
			                           text[i] == '_')) {
				++i;
			}
			continue;
		}
		out += text[i++];
	}
	return out;
}

bool
TileEngine::probeKey(const std::string &key, std::string &errOut)
{
	// Validate a key by fetching root.json and checking the HTTP status. Blocks
	// the calling (main) thread via waitInMainThread until the request resolves
	// — used before ACCEPTING a pasted key, so an invalid one is rejected with a
	// clear reason instead of silently failing to stream. Own AsyncSystem +
	// accessor so the live engine state is untouched.
	if (key.empty()) {
		errOut = "Paste a key first.";
		return false;
	}
	// Own small pool, stopped before returning: probeKey may run off the main
	// thread (linux/main.cpp) and is independent of init()/shutdown().
	auto workers = std::make_shared<WorkerPool>(2);
	struct StopOnExit
	{
		WorkerPool &pool;
		~StopOnExit()
		{
			pool.stop();
		}
	} stopOnExit{*workers};
	try {
		CesiumAsync::AsyncSystem async(workers);
		auto accessor = std::make_shared<CesiumCurl::CurlAssetAccessor>(curlOptions());
		const std::string url =
		    "https://tile.googleapis.com/v1/3dtiles/root.json?key=" + key;
		std::shared_ptr<CesiumAsync::IAssetRequest> req =
		    accessor->get(async, url, {}).waitInMainThread();
		const CesiumAsync::IAssetResponse *resp = req ? req->response() : nullptr;
		if (!resp) {
			errOut = "Could not reach Google — check your network.";
			return false;
		}
		const uint16_t s = resp->statusCode();
		if (s == 200) {
			return true;
		}
		if (s == 400 || s == 401 || s == 403) {
			errOut = "Key rejected by Google. Check the key and that the "
			         "'Map Tiles API' is enabled for it.";
		} else if (s == 429) {
			errOut = "Quota exceeded for this key (HTTP 429).";
		} else {
			errOut = "Google returned HTTP " + std::to_string(s) + ".";
		}
		return false;
	} catch (const std::exception &e) {
		// CesiumCurl's exception text is "GET `<url>` failed: ...", and the
		// URL carries the key; errOut is shown on screen and logged.
		errOut = std::string("Validation error: ") + earthviewRedactKey(e.what());
		return false;
	}
}

struct TileEngine::Impl
{
	// Declared before asyncSystem: the AsyncSystem (and every copy cesium
	// keeps) holds a reference to it.
	std::shared_ptr<WorkerPool> workers{std::make_shared<WorkerPool>(tileWorkerThreadCount())};
	CesiumAsync::AsyncSystem asyncSystem{workers};
	std::shared_ptr<CesiumUtility::CreditSystem> credits;
	std::unique_ptr<Cesium3DTilesSelection::Tileset> tileset;
	// A Google tileset set aside by the offline fallback. Its root request may
	// still be stuck in a curl call on a worker, so it is not destroyed on the
	// render thread mid-session (that would wait on the request); shutdown()
	// drains it with the live one.
	std::unique_ptr<Cesium3DTilesSelection::Tileset> retired;
	const Cesium3DTilesSelection::ViewUpdateResult *lastResult = nullptr;
	Cesium3DTilesSelection::ViewUpdateResult emptyResult;
	std::shared_ptr<std::atomic<uint64_t>> netRequests{std::make_shared<std::atomic<uint64_t>>(0)};
	// Set from cesium's loadErrorCallback (root tileset.json / root.json).
	std::shared_ptr<std::atomic<uint16_t>> rootLoadStatus{std::make_shared<std::atomic<uint16_t>>(0)};

	~Impl()
	{
		// Join from the owning thread, never from a worker that happens to
		// drop the last reference.
		workers->stop();
	}
};

TileEngine::TileEngine() : impl_(std::make_unique<Impl>()) {}

TileEngine::~TileEngine() = default;

const char *const kEarthviewSampleAttribution =
    "Sample data: IGN BD ORTHO & LiDAR HD, Licence Ouverte 2.0";

std::string
earthviewSampleDir()
{
	namespace fs = std::filesystem;
	std::error_code ec;
	auto has = [&ec](const fs::path &d) { return fs::is_regular_file(d / "tileset.json", ec); };
	if (const char *env = std::getenv("EARTHVIEW_SAMPLE_DIR"); env && *env) {
		return has(env) ? fs::absolute(env, ec).string() : std::string();
	}
	const fs::path exe = executableDir();
	if (exe.empty()) {
		return {};
	}
	for (const fs::path &d : {
	         exe / "paris_sample",                                         // Windows, dev builds
	         exe / ".." / "Resources" / "paris_sample",                    // macOS .app
	         exe / ".." / "share" / "displayxr-earthview" / "paris_sample", // Linux install
	     }) {
		if (has(d)) {
			return fs::weakly_canonical(d, ec).string();
		}
	}
	return {};
}

bool
TileEngine::init(Cesium3DTilesSelection::IPrepareRendererResources *prepare)
{
	prepare_ = prepare;
	fellBackToSample_ = false;
	fallbackReason_.clear();
	key_ = earthviewGetApiKey();
	const char *forceSample = std::getenv("EARTHVIEW_SAMPLE");
	const bool wantSample = forceSample && *forceSample && *forceSample != '0';
	if (key_.empty() || wantSample) {
		// No key: open the bundled sample instead of a blank screen. If it is
		// missing too, the app stays up and shows the key card (PRD §7.4).
		return initSample(prepare);
	}
	const std::string url =
	    (googleRootUrlOverride_.empty() ? std::string("https://tile.googleapis.com/v1/3dtiles/root.json")
	                                    : googleRootUrlOverride_) +
	    "?key=" + key_;
	if (!createTileset(prepare, url, /*injectKey=*/true, /*allowNetwork=*/true)) {
		return false;
	}
	source_ = TileSource::Google;
	attribution_ = AttributionInfo{};
	// Watch root.json from update(): a failure or a timeout opens the sample
	// instead of leaving an empty sky (a saved key on an offline machine).
	googleStart_ = std::chrono::steady_clock::now();
	googleRootSettled_ = false;
	return true;
}

bool
TileEngine::initSample(Cesium3DTilesSelection::IPrepareRendererResources *prepare)
{
	prepare_ = prepare;
	return openSample(prepare, /*retireCurrent=*/false);
}

bool
TileEngine::openSample(Cesium3DTilesSelection::IPrepareRendererResources *prepare,
                       bool retireCurrent)
{
	googleRootSettled_ = true;
	const std::string dir = earthviewSampleDir();
	if (dir.empty()) {
		if (!retireCurrent) {
			shutdown();
			source_ = TileSource::None;
		}
		return false;
	}
	const std::string url = fileUrlFromPath(std::filesystem::path(dir) / "tileset.json");
	if (!createTileset(prepare, url, /*injectKey=*/false, /*allowNetwork=*/false, retireCurrent)) {
		source_ = TileSource::None;
		return false;
	}
	source_ = TileSource::Sample;
	attribution_ = AttributionInfo{};
	attribution_.credits.push_back(kEarthviewSampleAttribution);
	return true;
}

uint64_t
TileEngine::networkRequestCount() const
{
	return impl_->netRequests->load(std::memory_order_relaxed);
}

void
TileEngine::checkGoogleRoot()
{
	if (googleRootSettled_ || source_ != TileSource::Google || !impl_->tileset) {
		return;
	}
	std::string reason;
	const uint16_t status = impl_->rootLoadStatus->load();
	CesiumAsync::SharedFuture<void> &rootReady = impl_->tileset->getRootTileAvailableEvent();
	if (rootReady.isReady()) {
		if (impl_->tileset->getRootTile() != nullptr) {
			googleRootSettled_ = true; // Google is streaming; nothing to do
			return;
		}
		reason = status != 0 && status != 200
		             ? "Google returned HTTP " + std::to_string(status) + " for root.json"
		             : std::string("Google root.json could not be fetched (no network?)");
	} else if (std::chrono::steady_clock::now() - googleStart_ > googleRootTimeout_) {
		reason = "Google root.json did not arrive within " +
		         std::to_string((long long)googleRootTimeout_.count()) + " ms";
	} else {
		return;
	}
	googleRootSettled_ = true;
	// Keep the Google tileset alive (retired) rather than destroying it here:
	// with a timeout its request still occupies a worker inside curl, and
	// destroying it would make the render thread wait on that request.
	if (openSample(prepare_, /*retireCurrent=*/true)) {
		fellBackToSample_ = true;
		fallbackReason_ = reason;
		fprintf(stderr, "tile_engine: %s; opened the bundled Paris sample\n", reason.c_str());
	} else {
		fprintf(stderr, "tile_engine: %s; no bundled sample to fall back to\n", reason.c_str());
	}
}

bool
TileEngine::createTileset(Cesium3DTilesSelection::IPrepareRendererResources *prepare,
                          const std::string &url,
                          bool injectKey,
                          bool allowNetwork,
                          bool retireCurrent)
{
	using namespace Cesium3DTilesSelection;

	if (retireCurrent) {
		// Offline fallback from update(): set the live tileset aside (see
		// Impl::retired) and keep the pool running.
		if (impl_->tileset) {
			if (impl_->retired) {
				impl_->retired.reset(); // at most one; never reached in practice
			}
			impl_->retired = std::move(impl_->tileset);
		}
		impl_->lastResult = nullptr;
		lastRenderTiles_ = 0;
	} else {
		// Re-callable: changing the key mid-session (via the entry card) drops
		// the old tileset first so we don't leak it / double-register content
		// types.
		shutdown();
		impl_->workers->start(); // shutdown() stopped the pool
		impl_->netRequests->store(0);
	}
	impl_->rootLoadStatus->store(0);

	spdlog::set_level(spdlog::level::critical); // mute per-request parse-warning spam

	// REQUIRED (M0 fact 1): without this the GltfConverters registry is empty
	// and every glb tile silently fails into the JSON tileset parser.
	Cesium3DTilesContent::registerAllTileContentTypes();

	// The bundled sample gets no network accessor at all (allowNetwork=false):
	// it must load the same with the network unplugged or firewalled.
	std::shared_ptr<CesiumAsync::IAssetAccessor> network;
	if (allowNetwork) {
		network = std::make_shared<CesiumCurl::CurlAssetAccessor>(curlOptions());
		if (injectKey) {
			network = std::make_shared<KeyInjectingAccessor>(network, key_);
		}
	}
	auto pAccessor = std::make_shared<FileOrNetworkAccessor>(network, impl_->netRequests);
	impl_->credits = std::make_shared<CesiumUtility::CreditSystem>();

	// Non-owning: TileRenderer is owned by the app and outlives the engine.
	std::shared_ptr<IPrepareRendererResources> pPrepare(prepare,
	                                                    [](IPrepareRendererResources *) {});

	TilesetExternals externals{pAccessor, pPrepare, impl_->asyncSystem, impl_->credits};

	TilesetOptions options;
	options.maximumScreenSpaceError = kMaxScreenSpaceError;
	options.mainThreadLoadingTimeLimit = kMainThreadLoadingTimeLimitMs;
	options.showCreditsOnScreen = true;
	// Never render holes during REPLACE refinement: keep the parent up until
	// ALL children are renderable. Default(false) kicks the parent while
	// children stream in — visible as missing ground where detail demand is
	// highest (close range / pointing down).
	options.forbidHoles = true;
	// Fog culling is tuned for globe-anchored cameras and silently drops
	// tiles by slant distance at low camera altitudes — seen as a smooth
	// arc of missing ground across the window. Our windowed-frustum SSE
	// already bounds the load; disable it.
	options.enableFogCulling = false;
	// Root tileset.json / root.json failures (HTTP status) feed the Google
	// offline fallback in checkGoogleRoot(). Transport errors (no network)
	// skip this callback; they show as a root that settled without a tile.
	options.loadErrorCallback = [status = impl_->rootLoadStatus](const TilesetLoadFailureDetails &d) {
		if (d.type == TilesetLoadType::TilesetJson) {
			status->store(d.statusCode ? d.statusCode : 1);
		}
	};

	impl_->tileset = std::make_unique<Tileset>(externals, url, options);
	return true;
}

void
TileEngine::shutdown()
{
	impl_->lastResult = nullptr;
	for (std::unique_ptr<Cesium3DTilesSelection::Tileset> *slot : {&impl_->tileset, &impl_->retired}) {
		if (!*slot) {
			continue;
		}
		// The Tileset dtor does not wait for tiles that are still loading;
		// they finish asynchronously and free() through the renderer on the
		// main thread. Keep pumping main-thread tasks until that completes,
		// so the caller can destroy the renderer and VkDevice afterwards.
		CesiumAsync::SharedFuture<void> destroyed = (*slot)->getAsyncDestructionCompleteEvent();
		slot->reset();
		const auto deadline = std::chrono::steady_clock::now() + kShutdownDrainTimeout;
		while (!destroyed.isReady() && std::chrono::steady_clock::now() < deadline) {
			impl_->asyncSystem.dispatchMainThreadTasks();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		if (!destroyed.isReady()) {
			fprintf(stderr,
			        "tile_engine: tileset async destruction did not finish within %lld ms; "
			        "continuing shutdown\n",
			        (long long)kShutdownDrainTimeout.count());
		}
	}
	impl_->workers->stop();
	lastRenderTiles_ = 0;
}

const Cesium3DTilesSelection::ViewUpdateResult &
TileEngine::update(const geo::GeoCamera &cam, double viewW, double viewH, double hfovRad,
                   double vfovRad)
{
	using namespace Cesium3DTilesSelection;

	checkGoogleRoot();
	if (!impl_->tileset) {
		lastRenderTiles_ = 0;
		return impl_->emptyResult;
	}

	// ViewState assumes an orthonormal dir/up pair; our geodetic up is not
	// perpendicular to a tilted view dir, which skews the culling frustum
	// (amplified at wide FOV). Re-orthogonalize.
	glm::dvec3 upOrtho = cam.up - cam.dir * glm::dot(cam.up, cam.dir);
	double ul = glm::length(upOrtho);
	upOrtho = ul > 1e-12 ? upOrtho / ul : glm::dvec3(0.0, 0.0, 1.0);

	// ONE mono symmetric ViewState — exactly cesium-unity's
	// CameraManager::unityCameraToViewState (the proven Google-P3DT path,
	// used even by the reference stereo Unity app). The display's off-axis
	// stereo is a render-time projection concern only; selection uses the
	// head camera's real forward/up with a symmetric frustum.
	ViewState view(cam.pos, cam.dir, upOrtho, glm::dvec2(viewW, viewH), hfovRad, vfovRad,
	               CesiumGeospatial::Ellipsoid::WGS84);

	const ViewUpdateResult &result = impl_->tileset->updateView({view});
	impl_->asyncSystem.dispatchMainThreadTasks();
	impl_->lastResult = &result;

	lastRenderTiles_ = 0;
	for (const auto &pTile : result.tilesToRenderThisFrame) {
		if (pTile->getContent().isRenderContent()) {
			++lastRenderTiles_;
		}
	}
	++frameCounter_;
	return result;
}

const AttributionInfo &
TileEngine::attribution()
{
	if (source_ == TileSource::Sample) {
		// One fixed credit for the whole sample (always shown, even before
		// the first tile lands); only the load counters move.
		if (impl_->lastResult) {
			attribution_.tilesInFlight = (int)(impl_->lastResult->workerThreadTileLoadQueueLength +
			                                   impl_->lastResult->mainThreadTileLoadQueueLength);
		}
		attribution_.renderTiles = lastRenderTiles_;
		return attribution_;
	}
	if (!impl_->lastResult || !impl_->credits ||
	    (frameCounter_ % kAttributionEveryNFrames) != 0) {
		return attribution_;
	}

	const auto &result = *impl_->lastResult;

	// Frequency count across visible render tiles: each tile carries its
	// credit list; combined copyright strings split on ';' (Google packs
	// several providers into one credit).
	std::map<std::string, int> counts;
	for (const auto &pTile : result.tilesToRenderThisFrame) {
		const auto &content = pTile->getContent();
		if (!content.isRenderContent()) {
			continue;
		}
		for (const auto &credit : content.getRenderContent()->getCredits()) {
			std::string text = stripHtml(impl_->credits->getHtml(credit));
			size_t start = 0;
			while (start <= text.size()) {
				size_t semi = text.find(';', start);
				std::string part = text.substr(
				    start, semi == std::string::npos ? std::string::npos : semi - start);
				// trim
				size_t b = part.find_first_not_of(" \t");
				size_t e = part.find_last_not_of(" \t");
				if (b != std::string::npos) {
					counts[part.substr(b, e - b + 1)]++;
				}
				if (semi == std::string::npos) {
					break;
				}
				start = semi + 1;
			}
		}
	}

	std::vector<std::pair<std::string, int>> sorted(counts.begin(), counts.end());
	std::sort(sorted.begin(), sorted.end(),
	          [](const auto &a, const auto &b) { return a.second > b.second; });

	attribution_.credits.clear();
	for (const auto &[text, n] : sorted) {
		attribution_.credits.push_back(text);
	}
	attribution_.tilesInFlight = (int)(result.workerThreadTileLoadQueueLength +
	                                   result.mainThreadTileLoadQueueLength);
	attribution_.renderTiles = lastRenderTiles_;
	return attribution_;
}
