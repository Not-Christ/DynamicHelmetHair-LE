// Plays Dynamic Helmet Hair and Hair Positioner against each other on one hair vertex buffer, without the game.
// HairPositionerModel follows the dynamic-buffer path of Hair Positioner 1.0's public source (MeshPatch.cpp: DynamicHolds,
// CaptureDynamic, CommitDynamic): compare three vertices, take the buffer as the rest when they differ, write moved(rest).
#include "HairBaseTracking.h"

#include <cstdlib>
#include <functional>
#include <iostream>
#include <random>
#include <string>

using namespace DynamicHelmetHair;

struct Point
{
	float x{};
	float y{};
	float z{};
};
using Points = std::vector<Point>;
using Move = std::function<Point(const Point&)>;

static int g_checks = 0;

static void Check(bool a_ok, const std::string& a_what)
{
	if (!a_ok) {
		std::cerr << "FAILED: " << a_what << "\n";
		std::exit(1);
	}
	++g_checks;
}

static float MaxDistance(const Points& a_lhs, const Points& a_rhs)
{
	float worst = a_lhs.size() == a_rhs.size() ? 0.0f : 1e9f;
	for (std::size_t i = 0; i < a_lhs.size() && i < a_rhs.size(); ++i) {
		worst = (std::max)({ worst, std::abs(a_lhs[i].x - a_rhs[i].x), std::abs(a_lhs[i].y - a_rhs[i].y), std::abs(a_lhs[i].z - a_rhs[i].z) });
	}
	return worst;
}

static Points Moved(const Points& a_points, const Move& a_move)
{
	Points out;
	for (const auto& p : a_points) {
		out.push_back(a_move(p));
	}
	return out;
}

// Move, turn about z, scale: what the sliders do.
static Move MakeMove(float a_dx, float a_dy, float a_dz, float a_degrees, float a_scale)
{
	const float c = std::cos(a_degrees * 0.0174533f);
	const float s = std::sin(a_degrees * 0.0174533f);
	return [=](const Point& p) {
		const float z = p.z - 120.0f;
		return Point{ (c * p.x - s * p.y) * a_scale + a_dx, (s * p.x + c * p.y) * a_scale + a_dy, z * a_scale + 120.0f + a_dz };
	};
}

static Points MakeHair(std::size_t a_count)
{
	std::mt19937                          rng(7);
	std::uniform_real_distribution<float> angle(0.0f, 6.2831853f);
	std::uniform_real_distribution<float> height(-1.0f, 1.0f);
	std::uniform_real_distribution<float> radius(6.5f, 9.5f);
	Points                                hair;
	for (std::size_t i = 0; i < a_count; ++i) {
		const float a = angle(rng);
		const float h = height(rng);
		const float r = radius(rng) * std::sqrt(1.0f - 0.8f * h * h);
		hair.push_back({ r * std::cos(a), r * std::sin(a), 120.0f + 8.0f * h });
	}
	return hair;
}

struct HairPositionerModel
{
	Move                       move;
	std::array<std::size_t, 3> checked;
	Points                     rest;
	std::array<Point, 3>       sample{};
	bool                       hasRest{ false };
	int                        writes{ 0 };

	bool Holds(const Points& a_buffer) const
	{
		if (!hasRest) {
			return false;
		}
		for (std::size_t i = 0; i < 3; ++i) {
			const auto& b = a_buffer[checked[i]];
			if (std::abs(b.x - sample[i].x) >= 1e-3f || std::abs(b.y - sample[i].y) >= 1e-3f || std::abs(b.z - sample[i].z) >= 1e-3f) {
				return false;
			}
		}
		return true;
	}

	void Apply(Points& a_buffer)
	{
		if (!Holds(a_buffer)) {
			rest = a_buffer;
			hasRest = true;
		}
		a_buffer = Moved(rest, move);
		for (std::size_t i = 0; i < 3; ++i) {
			sample[i] = a_buffer[checked[i]];
		}
		++writes;
	}

	void Poll(Points& a_buffer)
	{
		if (!Holds(a_buffer)) {
			Apply(a_buffer);
		}
	}
};

// Presses the hair above the ears into a shell, like a helmet fit: not an affine change.
static Points Fit(const Points& a_original)
{
	Points out = a_original;
	for (auto& p : out) {
		const float r = std::sqrt(p.x * p.x + p.y * p.y);
		if (p.z > 117.0f && r > 6.0f) {
			p.x *= 6.0f / r;
			p.y *= 6.0f / r;
		}
	}
	return out;
}

struct HelmetHairModel
{
	bool                      hadMorphBase{ false };
	Points                    original;
	Points                    fitted;
	HairBase::TakenFit<Point> taken;
	int                       fits{ 0 };

	void Solve(Points& a_buffer)
	{
		fitted = Fit(original);
		for (const auto v : HairBase::CheckedVertices(original.size())) {
			fitted[v] = original[v];
		}
		a_buffer = fitted;
		++fits;
	}

	void Equip(Points& a_buffer)
	{
		original = a_buffer;
		taken = {};
		Solve(a_buffer);
	}

	void Frame(Points& a_buffer)
	{
		switch (HairBase::InspectBuffer(a_buffer, fitted, hadMorphBase, original, taken)) {
		case HairBase::BufferContents::kOurFit:
			break;
		case HairBase::BufferContents::kNewOriginal:
			Solve(a_buffer);
			break;
		default:
			a_buffer = fitted;
		}
	}

	void Remove(Points& a_buffer)
	{
		HairBase::InspectBuffer(a_buffer, fitted, hadMorphBase, original, taken);
		a_buffer = HairBase::PositionsToRestore(original, taken);
	}
};

// 1.3.8: keeps the first positions it saw, writes its whole fit back whenever it is gone.
struct HelmetHair138Model
{
	Points original;
	Points fitted;

	void Equip(Points& a_buffer)
	{
		original = a_buffer;
		fitted = Fit(original);
		a_buffer = fitted;
	}
	void Frame(Points& a_buffer) const { a_buffer = fitted; }
	void Remove(Points& a_buffer) const { a_buffer = original; }
};

int main()
{
	constexpr std::size_t kCount = 4001;
	const Points          rest = MakeHair(kCount);
	const Move            slider = MakeMove(0.3f, -0.8f, 0.5f, 4.0f, 1.05f);
	const Move            slider2 = MakeMove(-0.4f, 0.2f, 1.1f, -7.0f, 0.93f);
	const auto            checked = HairBase::CheckedVertices(kCount);
	const std::array      otherChecked{ kCount / 5, kCount / 3, kCount / 4 * 3 };

	// The report: with 1.3.8 the offset grows every time the helmet comes off.
	{
		// Vertices that the fit really moves, or Hair Positioner would have nothing to notice.
		std::array<std::size_t, 3> pressed{};
		const Points               start = Moved(rest, slider);
		const Points               fit = Fit(start);
		for (std::size_t i = 0, n = 0; i < kCount && n < 3; ++i) {
			if (std::abs(fit[i].x - start[i].x) > 0.1f) {
				pressed[n++] = i;
			}
		}
		Points              buffer = rest;
		HairPositionerModel hp{ slider, pressed, {}, {}, false, 0 };
		HelmetHair138Model  dhh;
		hp.Poll(buffer);
		float last = 0.0f;
		for (int cycle = 0; cycle < 4; ++cycle) {
			dhh.Equip(buffer);
			for (int f = 0; f < 5; ++f) {
				hp.Poll(buffer);
				dhh.Frame(buffer);
			}
			dhh.Remove(buffer);
			hp.Poll(buffer);
			const float off = MaxDistance(buffer, start);
			Check(off > last + 0.3f, "1.3.8 model reproduces the growing offset");
			last = off;
		}
		std::cout << "1.3.8 model: hair is off by " << last << " units after 4 helmet removals\n";
	}

	// Hair already moved when the helmet goes on; many equip cycles.
	for (const bool otherSamples : { false, true }) {
		Points              buffer = rest;
		HairPositionerModel hp{ slider, otherSamples ? otherChecked : checked, {}, {}, false, 0 };
		HelmetHairModel     dhh;
		hp.Poll(buffer);
		const Points moved = Moved(rest, slider);
		const std::string tag = otherSamples ? " (it checks other vertices)" : "";
		for (int cycle = 0; cycle < 10; ++cycle) {
			dhh.Equip(buffer);
			const int writes = hp.writes;
			for (int f = 0; f < 20; ++f) {
				hp.Poll(buffer);
				dhh.Frame(buffer);
			}
			Check(MaxDistance(buffer, dhh.fitted) == 0.0f, "fit stays on while worn" + tag);
			Check(MaxDistance(dhh.original, moved) < 0.01f, "fit is solved from the moved hair" + tag);
			if (!otherSamples) {
				Check(hp.writes == writes, "Hair Positioner has nothing to redo while worn");
			}
			dhh.Remove(buffer);
			hp.Poll(buffer);
			hp.Poll(buffer);
			Check(MaxDistance(buffer, moved) < 0.01f, "hair is back where the sliders put it" + tag);
		}
		// Sliders changed with the helmet on.
		dhh.Equip(buffer);
		for (int f = 0; f < 5; ++f) {
			hp.Poll(buffer);
			dhh.Frame(buffer);
		}
		hp.move = slider2;
		hp.Apply(buffer);
		for (int f = 0; f < 5; ++f) {
			dhh.Frame(buffer);
			hp.Poll(buffer);
		}
		dhh.Frame(buffer);
		Check(MaxDistance(dhh.original, Moved(rest, slider2)) < 0.01f, "fit follows a slider change" + tag);
		Check(MaxDistance(buffer, dhh.fitted) == 0.0f, "fit is back after a slider change" + tag);
		dhh.Remove(buffer);
		hp.Poll(buffer);
		Check(MaxDistance(buffer, Moved(rest, slider2)) < 0.01f, "slider change survives removal" + tag);
	}

	// Save loaded with the helmet on: the fit goes on before Hair Positioner first sees the hair.
	for (const bool otherSamples : { false, true }) {
		const std::string   tag = otherSamples ? " (it checks other vertices)" : "";
		Points              buffer = rest;
		HairPositionerModel hp{ slider, otherSamples ? otherChecked : checked, {}, {}, false, 0 };
		HelmetHairModel     dhh;
		dhh.hadMorphBase = true;
		dhh.Equip(buffer);
		for (int f = 0; f < 20; ++f) {
			hp.Poll(buffer);
			dhh.Frame(buffer);
		}
		Check(MaxDistance(dhh.original, Moved(rest, slider)) < 0.01f, "loaded with helmet: fit is solved from the moved hair" + tag);
		Check(MaxDistance(buffer, dhh.fitted) == 0.0f, "loaded with helmet: fit stays on" + tag);
		Check(dhh.fits <= 2, "loaded with helmet: one new fit is enough" + tag);
		hp.move = slider2;
		hp.Apply(buffer);
		for (int f = 0; f < 5; ++f) {
			dhh.Frame(buffer);
			hp.Poll(buffer);
		}
		dhh.Frame(buffer);
		Check(MaxDistance(dhh.original, Moved(rest, slider2)) < 0.01f, "loaded with helmet: fit follows a slider change" + tag);
		dhh.Remove(buffer);
		hp.Poll(buffer);
		Check(MaxDistance(buffer, Moved(rest, slider2)) < 0.01f, "loaded with helmet: hair is right after removal" + tag);
		for (int cycle = 0; cycle < 5; ++cycle) {
			dhh.hadMorphBase = false;  // Hair Positioner removed it
			dhh.Equip(buffer);
			for (int f = 0; f < 5; ++f) {
				hp.Poll(buffer);
				dhh.Frame(buffer);
			}
			dhh.Remove(buffer);
			hp.Poll(buffer);
			hp.Poll(buffer);
			Check(MaxDistance(buffer, Moved(rest, slider2)) < 0.01f, "loaded with helmet: later cycles stay right" + tag);
		}
	}

	// Removed in the very frame Hair Positioner took the fit.
	{
		Points              buffer = rest;
		HairPositionerModel hp{ slider, checked, {}, {}, false, 0 };
		HelmetHairModel     dhh;
		dhh.Equip(buffer);
		hp.Poll(buffer);
		dhh.Remove(buffer);
		hp.Poll(buffer);
		Check(MaxDistance(buffer, Moved(rest, slider)) < 0.01f, "removed before the fit was put back");
	}

	// No other mod: the engine rebuilding the buffer, and a rewrite nobody can explain.
	{
		Points          buffer = rest;
		HelmetHairModel dhh;
		dhh.Equip(buffer);
		buffer = rest;
		dhh.Frame(buffer);
		Check(MaxDistance(buffer, dhh.fitted) == 0.0f && dhh.fits == 1, "engine rebuild: fit is put back without a new solve");
		for (std::size_t i = 0; i < buffer.size(); i += 3) {
			buffer[i].x += 1.0f + 0.01f * static_cast<float>(i % 17);
		}
		dhh.Frame(buffer);
		Check(MaxDistance(buffer, dhh.fitted) == 0.0f && dhh.fits == 1, "unknown rewrite: fit is put back");
		dhh.Remove(buffer);
		Check(MaxDistance(buffer, rest) == 0.0f, "removal restores the original exactly");
	}

	// A flat hairline shape must not break the map.
	{
		Points flat = MakeHair(500);
		for (auto& p : flat) {
			p.y = 3.0f;
		}
		HairBase::Affine map;
		Check(HairBase::FindAffine(flat, Moved(flat, slider), map), "flat shape: map found");
		Check(!HairBase::FindAffine(rest, Fit(rest), map), "a helmet fit is not mistaken for a move");
	}

	std::cout << g_checks << " hair base tracking checks passed\n";
}
