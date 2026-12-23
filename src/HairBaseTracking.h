// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 hasaryo
//
// This file is part of Dynamic Helmet Hair and is licensed under the
// GNU General Public License v3.0 or later with the CommonLibSSE-NG
// Modding Exception. See LICENSE.txt and EXCEPTIONS.md for details.

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

// Sharing a hair vertex buffer with a mod that moves the whole hairstyle (Hair Positioner).
//
// Such a mod keeps the hair's untouched "rest" positions, writes moved(rest) into the buffer, and checks a few vertices
// now and then. When they no longer hold what it wrote, it assumes the engine rebuilt the hair, takes whatever is in the
// buffer as the new rest, and moves that. If the buffer held our fit at that point, two things go wrong: the hair is
// drawn moved twice, and once the helmet comes off, the positions we put back are moved again, a bit further each time.
//
// Three rules keep the two apart:
//  - our fit leaves the vertices that get checked where they were, so the other mod sees nothing to redo;
//  - when the buffer was rewritten, work out what it was rewritten from. Moving, turning and scaling are affine, so the
//    new contents are an affine image of either the unfitted hair or of our fit;
//  - when the other mod did take our fit as its rest, undo that on removal by handing it the real rest.
namespace DynamicHelmetHair::HairBase
{
	constexpr float  kSameVertex = 1e-3f;
	constexpr double kMaxAffineError = 0.01;

	// Vertices Hair Positioner checks to see whether its positions are still there: first, middle and last.
	inline std::array<std::size_t, 3> CheckedVertices(std::size_t a_count) noexcept
	{
		return { 0, a_count / 2, a_count > 0 ? a_count - 1 : 0 };
	}

	struct Affine
	{
		std::array<std::array<double, 3>, 3> m{ { { 1.0, 0.0, 0.0 }, { 0.0, 1.0, 0.0 }, { 0.0, 0.0, 1.0 } } };
		std::array<double, 3>                t{};

		template <class Point>
		[[nodiscard]] Point operator()(const Point& a_p) const
		{
			const std::array<double, 3> v{ a_p.x, a_p.y, a_p.z };
			std::array<double, 3>       r = t;
			for (std::size_t i = 0; i < 3; ++i) {
				for (std::size_t j = 0; j < 3; ++j) {
					r[i] += m[i][j] * v[j];
				}
			}
			Point out = a_p;
			out.x = static_cast<float>(r[0]);
			out.y = static_cast<float>(r[1]);
			out.z = static_cast<float>(r[2]);
			return out;
		}
	};

	inline bool InvertMatrix(const std::array<std::array<double, 3>, 3>& a_m, std::array<std::array<double, 3>, 3>& a_out)
	{
		const auto cof = [&](std::size_t r0, std::size_t c0, std::size_t r1, std::size_t c1) {
			return a_m[r0][c0] * a_m[r1][c1] - a_m[r0][c1] * a_m[r1][c0];
		};
		const double det = a_m[0][0] * cof(1, 1, 2, 2) - a_m[0][1] * cof(1, 0, 2, 2) + a_m[0][2] * cof(1, 0, 2, 1);
		if (!std::isfinite(det) || std::abs(det) < 1e-12) {
			return false;
		}
		const double inv = 1.0 / det;
		a_out[0] = { cof(1, 1, 2, 2) * inv, -cof(0, 1, 2, 2) * inv, cof(0, 1, 1, 2) * inv };
		a_out[1] = { -cof(1, 0, 2, 2) * inv, cof(0, 0, 2, 2) * inv, -cof(0, 0, 1, 2) * inv };
		a_out[2] = { cof(1, 0, 2, 1) * inv, -cof(0, 0, 2, 1) * inv, cof(0, 0, 1, 1) * inv };
		return true;
	}

	inline bool Invert(const Affine& a_map, Affine& a_out)
	{
		if (!InvertMatrix(a_map.m, a_out.m)) {
			return false;
		}
		for (std::size_t i = 0; i < 3; ++i) {
			a_out.t[i] = 0.0;
			for (std::size_t j = 0; j < 3; ++j) {
				a_out.t[i] -= a_out.m[i][j] * a_map.t[j];
			}
		}
		return true;
	}

	// Least-squares affine map from a_from to a_to. False when some vertex ends up more than kMaxAffineError off, i.e.
	// a_to is not an affine image of a_from.
	template <class Point>
	bool FindAffine(const std::vector<Point>& a_from, const std::vector<Point>& a_to, Affine& a_out)
	{
		const std::size_t count = a_from.size();
		if (count < 4 || a_to.size() != count) {
			return false;
		}
		// A few vertices rule out most candidates, which matters when some mod rewrites the hair every frame.
		constexpr std::size_t kProbe = 64;
		if (count > kProbe * 4) {
			std::vector<Point> from(kProbe);
			std::vector<Point> to(kProbe);
			for (std::size_t i = 0; i < kProbe; ++i) {
				from[i] = a_from[i * count / kProbe];
				to[i] = a_to[i * count / kProbe];
			}
			if (!FindAffine(from, to, a_out)) {
				return false;
			}
		}
		const auto axes = [](const Point& a_p) { return std::array<double, 3>{ a_p.x, a_p.y, a_p.z }; };

		std::array<double, 3> meanFrom{};
		std::array<double, 3> meanTo{};
		for (std::size_t v = 0; v < count; ++v) {
			const auto f = axes(a_from[v]);
			const auto t = axes(a_to[v]);
			for (std::size_t i = 0; i < 3; ++i) {
				meanFrom[i] += f[i];
				meanTo[i] += t[i];
			}
		}
		for (std::size_t i = 0; i < 3; ++i) {
			meanFrom[i] /= static_cast<double>(count);
			meanTo[i] /= static_cast<double>(count);
			if (!std::isfinite(meanFrom[i]) || !std::isfinite(meanTo[i])) {
				return false;
			}
		}

		// Solve for the difference from the identity, so directions a flat shape says nothing about stay unchanged.
		std::array<std::array<double, 3>, 3> spread{};
		std::array<std::array<double, 3>, 3> shift{};
		for (std::size_t v = 0; v < count; ++v) {
			const auto            f = axes(a_from[v]);
			const auto            t = axes(a_to[v]);
			std::array<double, 3> df{};
			std::array<double, 3> dd{};
			for (std::size_t i = 0; i < 3; ++i) {
				df[i] = f[i] - meanFrom[i];
				dd[i] = (t[i] - meanTo[i]) - df[i];
			}
			for (std::size_t i = 0; i < 3; ++i) {
				for (std::size_t j = 0; j < 3; ++j) {
					spread[i][j] += df[i] * df[j];
					shift[i][j] += dd[i] * df[j];
				}
			}
		}
		const double ridge = 1e-9 * (spread[0][0] + spread[1][1] + spread[2][2]) + 1e-12;
		for (std::size_t i = 0; i < 3; ++i) {
			spread[i][i] += ridge;
		}
		std::array<std::array<double, 3>, 3> inverse{};
		if (!InvertMatrix(spread, inverse)) {
			return false;
		}

		a_out = Affine{};
		for (std::size_t i = 0; i < 3; ++i) {
			for (std::size_t j = 0; j < 3; ++j) {
				for (std::size_t k = 0; k < 3; ++k) {
					a_out.m[i][j] += shift[i][k] * inverse[k][j];
				}
			}
			a_out.t[i] = meanTo[i];
			for (std::size_t j = 0; j < 3; ++j) {
				a_out.t[i] -= a_out.m[i][j] * meanFrom[j];
			}
		}

		for (std::size_t v = 0; v < count; ++v) {
			const auto p = a_out(a_from[v]);
			if (!(std::abs(static_cast<double>(p.x) - a_to[v].x) <= kMaxAffineError &&
			      std::abs(static_cast<double>(p.y) - a_to[v].y) <= kMaxAffineError &&
			      std::abs(static_cast<double>(p.z) - a_to[v].z) <= kMaxAffineError)) {
				return false;
			}
		}
		return true;
	}

	template <class Point>
	bool SamePositions(const std::vector<Point>& a_lhs, const std::vector<Point>& a_rhs)
	{
		return std::equal(a_lhs.begin(), a_lhs.end(), a_rhs.begin(), a_rhs.end(), [](const Point& a_a, const Point& a_b) {
			return std::abs(a_a.x - a_b.x) <= kSameVertex && std::abs(a_a.y - a_b.y) <= kSameVertex && std::abs(a_a.z - a_b.z) <= kSameVertex;
		});
	}

	// Set once another mod has taken our fit as the hair's rest positions.
	template <class Point>
	struct TakenFit
	{
		std::vector<Point> rest;           // what it should have taken; put back on removal, so it takes that instead
		std::vector<Point> fit;            // the fit it took
		std::vector<Point> firstOriginal;  // the unfitted positions before that
		bool               corrected{ false };

		[[nodiscard]] bool Active() const { return !rest.empty(); }
	};

	enum class BufferContents : std::uint8_t
	{
		kOurFit,        // nothing was rewritten
		kSameOriginal,  // rewritten, but the unfitted hair is still the same: put the fit back
		kNewOriginal,   // the unfitted hair changed; a_original was updated and the hair needs a new fit
		kUnknown        // rewritten with something else: put the fit back
	};

	// Works out what a_current, the buffer's contents now, says about the unfitted hair. a_original is what a_fitted (the
	// positions we wrote last) was solved from. a_hadMorphBase: the shape still had its FaceGen base positions when
	// a_original was captured. Hair Positioner removes those the first time it moves a shape.
	template <class Point>
	BufferContents InspectBuffer(
		const std::vector<Point>& a_current,
		const std::vector<Point>& a_fitted,
		bool                      a_hadMorphBase,
		std::vector<Point>&       a_original,
		TakenFit<Point>&          a_taken)
	{
		if (a_current.size() != a_original.size() || a_current.size() != a_fitted.size()) {
			return BufferContents::kUnknown;
		}
		if (SamePositions(a_current, a_fitted)) {
			return BufferContents::kOurFit;
		}
		if (SamePositions(a_current, a_original)) {
			return BufferContents::kSameOriginal;
		}

		Affine map;
		if (FindAffine(a_original, a_current, map)) {
			a_original = a_current;
			a_taken = {};
			return BufferContents::kNewOriginal;
		}

		const bool tookEarlierFit = a_taken.Active() && FindAffine(a_taken.fit, a_current, map);
		if (!tookEarlierFit && !FindAffine(a_fitted, a_current, map)) {
			return BufferContents::kUnknown;
		}

		if (!a_taken.Active()) {
			// The checked vertices keep a mod that already moved this hair from taking our fit, so it first saw the
			// hair with our fit on it (a save loaded with the helmet on): the original has not been moved yet.
			a_taken.rest = a_original;
			a_taken.firstOriginal = a_original;
			a_taken.fit = a_fitted;
		} else if (!tookEarlierFit) {
			// It took a second fit, so it checks other vertices than we leave alone, and it may well have moved the
			// original already. Then the real rest is one move further back.
			a_taken.fit = a_fitted;
			Affine back;
			if (!a_taken.corrected && !a_hadMorphBase && Invert(map, back)) {
				std::transform(a_taken.firstOriginal.begin(), a_taken.firstOriginal.end(), a_taken.rest.begin(), back);
			}
			a_taken.corrected = true;
		}

		std::vector<Point> moved(a_taken.rest.size());
		std::transform(a_taken.rest.begin(), a_taken.rest.end(), moved.begin(), map);
		if (SamePositions(moved, a_original)) {
			return BufferContents::kSameOriginal;
		}
		a_original = std::move(moved);
		return BufferContents::kNewOriginal;
	}

	// What to leave in the buffer once the fit comes off.
	template <class Point>
	const std::vector<Point>& PositionsToRestore(const std::vector<Point>& a_original, const TakenFit<Point>& a_taken)
	{
		return a_taken.Active() ? a_taken.rest : a_original;
	}
}
