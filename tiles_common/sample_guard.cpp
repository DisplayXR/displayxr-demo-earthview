// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0

#include "sample_guard.h"

#include <algorithm>
#include <cmath>

namespace earthview {

namespace {

// Sample centre (the Eiffel Tower) at its ground level: ~33 m NGF-IGN69
// altitude + ~44.6 m geoid undulation = ellipsoid height. Must match
// scripts/paris_sample/make_paris_sample.py.
constexpr double kCenterLonDeg = 2.29450;
constexpr double kCenterLatDeg = 48.85826;
constexpr double kGroundEllipsoidM = 78.0;

// Episode hysteresis: the episode ends only once the camera is this far back
// inside every edge and below the hint ceiling.
constexpr double kEpisodeExitInsetM = 150.0;
// Time constant of the ease back toward the allowed box.
constexpr double kEaseTauS = 0.35;

const glm::dmat4 &
centerFrame()
{
	static const glm::dmat4 f = [] {
		geo::Bookmark b{"", kCenterLonDeg, kCenterLatDeg, kGroundEllipsoidM, 0, 0, 0};
		return geo::enuFrame(geo::bookmarkTarget(b));
	}();
	return f;
}

const glm::dmat4 &
centerFromEcef()
{
	static const glm::dmat4 m = glm::inverse(centerFrame());
	return m;
}

} // namespace

void
SampleGuard::startHint()
{
	hintShownThisEpisode_ = true;
	if (hintsShown_ >= kMaxHintsPerSession) {
		return;
	}
	++hintsShown_;
	hintTimeLeft_ = kHintSeconds;
}

void
SampleGuard::requestHint()
{
	// An explicit request (another city) always gets a hint, within the
	// session cap, but does not reopen one that is already showing.
	if (hintVisible()) {
		return;
	}
	startHint();
}

void
SampleGuard::update(geo::GeoNav &nav, double dt, bool active)
{
	hintTimeLeft_ = std::max(0.0, hintTimeLeft_ - dt);
	if (!active) {
		inEpisode_ = false;
		hintShownThisEpisode_ = false;
		hintTimeLeft_ = 0.0;
		edgeAmount_ = 0.0;
		nav.sampleCityRequested = false;
		return;
	}
	if (nav.sampleCityRequested) {
		nav.sampleCityRequested = false;
		requestHint();
	}

	// Where the user is looking: the diorama's centre when orbiting a
	// tabletop, else the camera's point of interest — targetDist along the
	// view, or the ground under the view ray if that is nearer (a focus orbit
	// sets targetDist from the stereo scale, not the true distance). Height is
	// the camera's own, so a zoom-out counts too.
	glm::dvec3 probe = nav.orbitCenter;
	if (!nav.orbitAcquired) {
		const double ground = geo::rayGroundDistanceM(nav.cam.pos, nav.cam.dir);
		const double d = ground > 0.0 ? std::min(ground, nav.targetDist) : nav.targetDist;
		probe = nav.cam.pos + nav.cam.dir * d;
	}
	glm::dvec3 enu = glm::dvec3(centerFromEcef() * glm::dvec4(probe, 1.0));
	const double up = glm::dvec3(centerFromEcef() * glm::dvec4(nav.cam.pos, 1.0)).z;
	enu.z = up;

	const double out = std::max(std::abs(enu.x), std::abs(enu.y)) - kHalfSizeM;
	edgeAmount_ = std::clamp(std::max(out / kOvershootM,
	                                  (up - kHintCeilingM) / (kClampCeilingM - kHintCeilingM)),
	                         0.0, 1.0);

	// Edge episodes.
	const bool beyond = out > 0.0 || up > kHintCeilingM;
	const bool wellInside = out < -kEpisodeExitInsetM && up < kHintCeilingM - kEpisodeExitInsetM;
	if (beyond && !inEpisode_) {
		inEpisode_ = true;
		if (!hintShownThisEpisode_) {
			startHint();
		}
	} else if (inEpisode_ && wellInside) {
		inEpisode_ = false;
		hintShownThisEpisode_ = false;
	}

	// Soft clamp: ease the probe back into the allowed box.
	const double lim = kHalfSizeM + kOvershootM;
	glm::dvec3 target(std::clamp(enu.x, -lim, lim), std::clamp(enu.y, -lim, lim),
	                  std::min(enu.z, kClampCeilingM));
	if (target != enu) {
		const double a = 1.0 - std::exp(-std::max(dt, 0.0) / kEaseTauS);
		const glm::dvec3 stepEnu = (target - enu) * a;
		const glm::dvec3 stepEcef = glm::dvec3(centerFrame() * glm::dvec4(stepEnu, 0.0));
		nav.cam.pos += stepEcef;
		if (nav.orbitAcquired) {
			nav.orbitCenter += stepEcef;
		}
	}
	if (!nav.orbitAcquired && nav.targetDist > kMaxTargetDistM) {
		const double a = 1.0 - std::exp(-std::max(dt, 0.0) / kEaseTauS);
		nav.targetDist += (kMaxTargetDistM - nav.targetDist) * a;
	}
}

} // namespace earthview
