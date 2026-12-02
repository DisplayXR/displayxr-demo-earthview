// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// sample_guard — keeps the camera near the bundled keyless Paris sample and
// decides when to show the gentle "edge of the sample" hint. Platform-neutral:
// each leg calls update() once per frame after its own navigation and renders
// the chip / hint text in its own UI.
//
// Behaviour:
//  * While the point the user looks at (along the view, see update()) is inside
//    the sample's 2.4 km square, and the camera is below kHintCeilingM,
//    nothing happens.
//  * Past an edge or above that height, an "edge episode" starts and the hint
//    shows once for that episode (kHintSeconds, or until dismissed). It is never
//    modal and never repeats within an episode; the episode ends only when the
//    camera is back well inside. At most kMaxHintsPerSession per run.
//  * That point may drift kOvershootM past an edge (where the scene fades into
//    the clear colour); beyond that it eases back, as it does above
//    kClampCeilingM. targetDist is capped so a zoom-out cannot run away.

#pragma once

#include "geo_math.h"

namespace earthview {

class SampleGuard
{
public:
	// Half-width of the sample square (metres, ENU at its centre).
	static constexpr double kHalfSizeM = 1200.0;
	static constexpr double kOvershootM = 350.0;
	static constexpr double kHintCeilingM = 1400.0; // height above the sample's ground
	static constexpr double kClampCeilingM = 1900.0;
	static constexpr double kMaxTargetDistM = 2200.0;
	static constexpr double kHintSeconds = 9.0;
	static constexpr int kMaxHintsPerSession = 3;

	// `active` = the sample is what is on screen. When false the guard resets
	// (a key was entered) and never touches the camera.
	void
	update(geo::GeoNav &nav, double dt, bool active);

	// Show the hint now (e.g. the user asked for another city), counting as
	// an episode of its own.
	void
	requestHint();

	void
	dismissHint()
	{
		hintTimeLeft_ = 0.0;
	}

	bool
	hintVisible() const
	{
		return hintTimeLeft_ > 0.0;
	}

	// 0 inside the sample, rising to 1 at the overshoot limit — a UI may use
	// it to fade or tint; the guard itself only moves the camera.
	double
	edgeAmount() const
	{
		return edgeAmount_;
	}

	static const char *
	chipText()
	{
		return "Coarse preview of Paris. Add a Google key for full detail";
	}
	// For one-line chrome that must also fit the attribution (Windows bar).
	static const char *
	chipTextShort()
	{
		return "Coarse preview. Add a Google key for full detail";
	}
	static const char *
	hintText()
	{
		return "You've reached the edge of the sample. Add a Google Maps key to load the rest of "
		       "the world";
	}
	// For one-line chrome that must also fit the attribution (Windows bar).
	static const char *
	hintTextShort()
	{
		return "Edge of the sample. Add a Google Maps key to load the rest of the world";
	}
	static const char *
	attributionShort()
	{
		return "Data \xc2\xa9 IGN, Licence Ouverte 2.0";
	}

private:
	void
	startHint();

	bool inEpisode_ = false;
	bool hintShownThisEpisode_ = false;
	int hintsShown_ = 0;
	double hintTimeLeft_ = 0.0;
	double edgeAmount_ = 0.0;
};

} // namespace earthview
