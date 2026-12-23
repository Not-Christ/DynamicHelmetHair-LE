// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 hasaryo
//
// This file is part of Dynamic Helmet Hair and is licensed under the
// GNU General Public License v3.0 or later with the CommonLibSSE-NG
// Modding Exception. See LICENSE.txt and EXCEPTIONS.md for details.

#include "HairSolver.h"
#include "HairBaseTracking.h"
#include "HeadgearInspector.h"
#include "Settings.h"

#include "REX/W32/D3D11.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

namespace DynamicHelmetHair::HairSolver
{
	namespace
	{
		constexpr float kMinRayDist = 1.0f;
		constexpr float kMinHitDist = 1.5f;
		constexpr float kMinRadius = 2.0f;

		const char* SafeStr(const char* a_str)
		{
			return (a_str && a_str[0] != '\0') ? a_str : "<unnamed>";
		}

		// ---- Fit cache ----------------------------------------------------------------------------------------
		// Other mods can rebuild an actor's 3D every few seconds (Papyrus QueueNiNodeUpdate, body morph and
		// overlay updates). Each rebuild hands the solver new helmet and hair objects with the same content, and
		// re-solving them cost 100+ ms of raycasting on the main thread per rebuild. The solver therefore keeps the
		// results of its raycasting stages keyed by a hash of everything each stage reads (helmet, head and hair
		// geometry in head space, skin transforms, settings), and reuses them when that content repeats. Buffers are
		// still rebuilt and swapped as before; only the pure computation is skipped.

		// Bump when a cached stage's computation changes, so results from older code are never reused.
		constexpr std::uint64_t kFitCacheVersion = 1;

		class FitHasher
		{
		public:
			FitHasher& Bytes(const void* a_data, std::size_t a_size) noexcept
			{
				const auto* p = static_cast<const std::uint8_t*>(a_data);
				Word(static_cast<std::uint64_t>(a_size) ^ 0xA5A5A5A5A5A5A5A5ULL);
				while (a_size >= 8) {
					std::uint64_t w = 0;
					std::memcpy(&w, p, 8);
					Word(w);
					p += 8;
					a_size -= 8;
				}
				if (a_size > 0) {
					std::uint64_t w = 0;
					std::memcpy(&w, p, a_size);
					Word(w);
				}
				return *this;
			}

			template <class T>
				requires std::is_trivially_copyable_v<T>
			FitHasher& Value(const T& a_value) noexcept
			{
				return Bytes(&a_value, sizeof(T));
			}

			template <class T>
				requires std::is_trivially_copyable_v<T>
			FitHasher& Vector(const std::vector<T>& a_values) noexcept
			{
				return Bytes(a_values.data(), a_values.size() * sizeof(T));
			}

			FitHasher& Bools(const std::vector<bool>& a_values) noexcept
			{
				Word(static_cast<std::uint64_t>(a_values.size()));
				std::uint64_t w = 0;
				for (std::size_t i = 0; i < a_values.size(); ++i) {
					w |= static_cast<std::uint64_t>(a_values[i]) << (i & 63);
					if ((i & 63) == 63) {
						Word(w);
						w = 0;
					}
				}
				Word(w);
				return *this;
			}

			[[nodiscard]] std::uint64_t Finish() const noexcept { return Mix(_h ^ 0x5851F42D4C957F2DULL); }

		private:
			static std::uint64_t Mix(std::uint64_t a_x) noexcept
			{
				a_x ^= a_x >> 30;
				a_x *= 0xBF58476D1CE4E5B9ULL;
				a_x ^= a_x >> 27;
				a_x *= 0x94D049BB133111EBULL;
				a_x ^= a_x >> 31;
				return a_x;
			}

			void Word(std::uint64_t a_w) noexcept { _h = Mix(_h ^ a_w) + 0x9E3779B97F4A7C15ULL; }

			std::uint64_t _h{ kFitCacheVersion * 0x9E3779B97F4A7C15ULL };
		};

		// Small least-recently-used map from a content hash to an immutable result. Holds at most a_maxEntries results
		// and, when a byte limit is given, at most that many bytes as reported to Insert (the newest is always kept).
		template <class T>
		class FitMemo
		{
		public:
			explicit FitMemo(std::size_t a_maxEntries, std::size_t a_maxBytes = (std::numeric_limits<std::size_t>::max)()) :
				_maxEntries(a_maxEntries),
				_maxBytes(a_maxBytes)
			{}

			[[nodiscard]] std::shared_ptr<const T> Find(std::uint64_t a_key)
			{
				std::scoped_lock lock(_mutex);
				const auto       it = _entries.find(a_key);
				if (it == _entries.end()) {
					return nullptr;
				}
				_order.splice(_order.begin(), _order, it->second.orderIt);
				return it->second.value;
			}

			std::shared_ptr<const T> Insert(std::uint64_t a_key, T a_value, std::size_t a_bytes = 0)
			{
				auto             value = std::make_shared<const T>(std::move(a_value));
				std::scoped_lock lock(_mutex);
				if (auto it = _entries.find(a_key); it != _entries.end()) {
					_bytes = _bytes - it->second.bytes + a_bytes;
					it->second.value = value;
					it->second.bytes = a_bytes;
					_order.splice(_order.begin(), _order, it->second.orderIt);
				} else {
					_order.push_front(a_key);
					_entries.emplace(a_key, Entry{ value, _order.begin(), a_bytes });
					_bytes += a_bytes;
				}
				while ((_entries.size() > _maxEntries || _bytes > _maxBytes) && _order.size() > 1) {
					const auto oldest = _entries.find(_order.back());
					_bytes -= oldest->second.bytes;
					_entries.erase(oldest);
					_order.pop_back();
				}
				return value;
			}

			void Clear()
			{
				std::scoped_lock lock(_mutex);
				_entries.clear();
				_order.clear();
				_bytes = 0;
			}

		private:
			struct Entry
			{
				std::shared_ptr<const T>           value;
				std::list<std::uint64_t>::iterator orderIt;
				std::size_t                        bytes{ 0 };
			};

			std::mutex                                  _mutex;
			std::size_t                                 _maxEntries;
			std::size_t                                 _maxBytes;
			std::size_t                                 _bytes{ 0 };
			std::list<std::uint64_t>                    _order;  // most recently used first
			std::unordered_map<std::uint64_t, Entry>    _entries;
		};

		// Per-solve count of fit cache hits and misses, for the "Solve complete" log line.
		struct FitCacheStats
		{
			std::uint32_t hits{ 0 };
			std::uint32_t misses{ 0 };

			void Count(bool a_hit) noexcept { ++(a_hit ? hits : misses); }
		};

		float HalfToFloat(std::uint16_t a_h) noexcept
		{
			const std::uint32_t sign = static_cast<std::uint32_t>(a_h & 0x8000u) << 16;
			const std::uint32_t exp = (a_h >> 10) & 0x1Fu;
			const std::uint32_t mant = a_h & 0x03FFu;

			std::uint32_t outBits = 0;
			if (exp == 0) {
				if (mant == 0) {
					outBits = sign;
				} else {
					std::uint32_t m = mant;
					std::uint32_t e = 127 - 14;
					while ((m & 0x0400u) == 0) {
						m <<= 1;
						--e;
					}
					m &= 0x03FFu;
					outBits = sign | (e << 23) | (m << 13);
				}
			} else if (exp == 31) {
				outBits = sign | 0x7F800000u | (mant << 13);
			} else {
				outBits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
			}
			return std::bit_cast<float>(outBits);
		}

		std::uint16_t FloatToHalf(float a_f) noexcept
		{
			const std::uint32_t bits = std::bit_cast<std::uint32_t>(a_f);
			const std::uint16_t sign = static_cast<std::uint16_t>((bits >> 16) & 0x8000u);
			const std::int32_t  exp = static_cast<std::int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
			std::uint32_t       mant = bits & 0x007FFFFFu;

			if (exp <= 0) {
				if (exp < -10) {
					return sign;
				}
				mant |= 0x00800000u;
				const std::uint32_t shift = static_cast<std::uint32_t>(14 - exp);
				std::uint32_t       halfMant = mant >> shift;
				if ((mant >> (shift - 1)) & 1u) {
					halfMant += 1u;
				}
				return static_cast<std::uint16_t>(sign | halfMant);
			}
			if (exp >= 31) {
				return static_cast<std::uint16_t>(sign | 0x7BFFu);
			}
			return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exp) << 10) | (mant >> 13));
		}

		struct AABB
		{
			RE::NiPoint3 min{
				(std::numeric_limits<float>::max)(),
				(std::numeric_limits<float>::max)(),
				(std::numeric_limits<float>::max)()
			};
			RE::NiPoint3 max{
				(std::numeric_limits<float>::lowest)(),
				(std::numeric_limits<float>::lowest)(),
				(std::numeric_limits<float>::lowest)()
			};

			void Expand(const RE::NiPoint3& a_p) noexcept
			{
				min.x = (std::min)(min.x, a_p.x);
				min.y = (std::min)(min.y, a_p.y);
				min.z = (std::min)(min.z, a_p.z);
				max.x = (std::max)(max.x, a_p.x);
				max.y = (std::max)(max.y, a_p.y);
				max.z = (std::max)(max.z, a_p.z);
			}

			void Expand(const AABB& a_other) noexcept
			{
				if (!a_other.IsValid()) {
					return;
				}
				Expand(a_other.min);
				Expand(a_other.max);
			}

			[[nodiscard]] bool IsValid() const noexcept
			{
				return min.x <= max.x && min.y <= max.y && min.z <= max.z;
			}

			[[nodiscard]] RE::NiPoint3 Centroid() const noexcept
			{
				return RE::NiPoint3(
					0.5f * (min.x + max.x),
					0.5f * (min.y + max.y),
					0.5f * (min.z + max.z));
			}

			[[nodiscard]] int LongestAxis() const noexcept
			{
				const float dx = max.x - min.x;
				const float dy = max.y - min.y;
				const float dz = max.z - min.z;
				if (dx >= dy && dx >= dz) {
					return 0;
				}
				return (dy >= dz) ? 1 : 2;
			}

			[[nodiscard]] bool IntersectRay(
				const RE::NiPoint3& a_orig,
				const RE::NiPoint3& a_invDir,
				float               a_tMax,
				float&              a_outTEntry) const noexcept
			{
				float tmin = 0.0f;
				float tmax = a_tMax;

				for (int axis = 0; axis < 3; ++axis) {
					const float invD = a_invDir[axis];
					float       t0 = (min[axis] - a_orig[axis]) * invD;
					float       t1 = (max[axis] - a_orig[axis]) * invD;
					if (invD < 0.0f) {
						std::swap(t0, t1);
					}
					tmin = t0 > tmin ? t0 : tmin;
					tmax = t1 < tmax ? t1 : tmax;
					if (tmax < tmin) {
						return false;
					}
				}

				a_outTEntry = tmin;
				return true;
			}

			[[nodiscard]] bool IntersectRayRange(
				const RE::NiPoint3& a_orig,
				const RE::NiPoint3& a_invDir,
				float               a_tMin,
				float               a_tMax,
				float&              a_outTEntry,
				float&              a_outTExit) const noexcept
			{
				float tmin = a_tMin;
				float tmax = a_tMax;

				for (int axis = 0; axis < 3; ++axis) {
					const float invD = a_invDir[axis];
					float       t0 = (min[axis] - a_orig[axis]) * invD;
					float       t1 = (max[axis] - a_orig[axis]) * invD;
					if (invD < 0.0f) {
						std::swap(t0, t1);
					}
					tmin = t0 > tmin ? t0 : tmin;
					tmax = t1 < tmax ? t1 : tmax;
					if (tmax < tmin) {
						return false;
					}
				}

				a_outTEntry = tmin;
				a_outTExit = tmax;
				return true;
			}
		};

		struct Triangle
		{
			RE::NiPoint3 v0;
			RE::NiPoint3 v1;
			RE::NiPoint3 v2;
			RE::NiPoint3 centroid;
			AABB         bounds;
		};

		struct BVHNode
		{
			AABB          bounds;
			std::uint32_t leftFirst{ 0 };
			std::uint32_t triCount{ 0 };
		};

		bool IntersectTriangleDoubleSided(
			const RE::NiPoint3& a_orig,
			const RE::NiPoint3& a_dir,
			const Triangle&     a_tri,
			float               a_tMin,
			float               a_tMax,
			float&              a_outT) noexcept
		{
			constexpr float kDetEps = 1e-8f;
			constexpr float kBaryEps = 1e-5f;

			const RE::NiPoint3 e1 = a_tri.v1 - a_tri.v0;
			const RE::NiPoint3 e2 = a_tri.v2 - a_tri.v0;
			const RE::NiPoint3 pvec = a_dir.Cross(e2);
			const float        det = e1.Dot(pvec);

			if (std::abs(det) < kDetEps) {
				return false;
			}

			const float        invDet = 1.0f / det;
			const RE::NiPoint3 tvec = a_orig - a_tri.v0;
			const float        u = tvec.Dot(pvec) * invDet;
			if (u < -kBaryEps || u > 1.0f + kBaryEps) {
				return false;
			}

			const RE::NiPoint3 qvec = tvec.Cross(e1);
			const float        v = a_dir.Dot(qvec) * invDet;
			if (v < -kBaryEps || (u + v) > 1.0f + kBaryEps) {
				return false;
			}

			const float t = e2.Dot(qvec) * invDet;
			if (t <= a_tMin || t >= a_tMax) {
				return false;
			}

			a_outT = t;
			return true;
		}

		class HelmetBVH
		{
		public:
			void Build(std::vector<Triangle> a_tris)
			{
				_tris = std::move(a_tris);
				_nodes.clear();
				if (_tris.empty()) {
					return;
				}

				_nodes.reserve(_tris.size() * 2);
				_nodes.emplace_back();
				BuildRecursive(0, 0, static_cast<std::uint32_t>(_tris.size()));
				_nodes.shrink_to_fit();  // built trees are kept in g_helmetBVHMemo / g_headBVHMemo
			}

			[[nodiscard]] bool Empty() const noexcept { return _nodes.empty(); }
			[[nodiscard]] const std::vector<Triangle>& Triangles() const noexcept { return _tris; }

			[[nodiscard]] bool IntersectClosest(
				const RE::NiPoint3& a_orig,
				const RE::NiPoint3& a_dir,
				float               a_tMin,
				float               a_tMax,
				float&              a_outT) const noexcept
			{
				if (_nodes.empty()) {
					return false;
				}

				const RE::NiPoint3 invDir(
					std::abs(a_dir.x) > 1e-12f ? (1.0f / a_dir.x) : 1e30f,
					std::abs(a_dir.y) > 1e-12f ? (1.0f / a_dir.y) : 1e30f,
					std::abs(a_dir.z) > 1e-12f ? (1.0f / a_dir.z) : 1e30f);

				float rootEntry = 0.0f;
				if (!_nodes[0].bounds.IntersectRay(a_orig, invDir, a_tMax, rootEntry)) {
					return false;
				}

				std::uint32_t stack[64]{};
				std::uint32_t sp = 0;
				stack[sp++] = 0;

				float closestT = a_tMax;
				bool  hit = false;

				while (sp > 0) {
					const auto& node = _nodes[stack[--sp]];
					if (node.triCount > 0) {
						const std::uint32_t end = node.leftFirst + node.triCount;
						for (std::uint32_t i = node.leftFirst; i < end; ++i) {
							float t = 0.0f;
							if (IntersectTriangleDoubleSided(a_orig, a_dir, _tris[i], a_tMin, closestT, t)) {
								closestT = t;
								hit = true;
							}
						}
						continue;
					}

					const std::uint32_t leftIdx = node.leftFirst;
					const std::uint32_t rightIdx = node.leftFirst + 1;

					float      tLeft = 0.0f;
					float      tRight = 0.0f;
					const bool hitLeft = _nodes[leftIdx].bounds.IntersectRay(a_orig, invDir, closestT, tLeft);
					const bool hitRight = _nodes[rightIdx].bounds.IntersectRay(a_orig, invDir, closestT, tRight);

					if (hitLeft && hitRight) {
						if (tLeft < tRight) {
							if (sp < 64) stack[sp++] = rightIdx;
							if (sp < 64) stack[sp++] = leftIdx;
						} else {
							if (sp < 64) stack[sp++] = leftIdx;
							if (sp < 64) stack[sp++] = rightIdx;
						}
					} else if (hitLeft) {
						if (sp < 64) stack[sp++] = leftIdx;
					} else if (hitRight) {
						if (sp < 64) stack[sp++] = rightIdx;
					}
				}

				if (hit) {
					a_outT = closestT;
				}
				return hit;
			}

			[[nodiscard]] bool IntersectFarthest(
				const RE::NiPoint3& a_orig,
				const RE::NiPoint3& a_dir,
				float               a_tMin,
				float               a_tMax,
				float&              a_outT) const noexcept
			{
				if (_nodes.empty()) {
					return false;
				}

				const RE::NiPoint3 invDir(
					std::abs(a_dir.x) > 1e-12f ? (1.0f / a_dir.x) : 1e30f,
					std::abs(a_dir.y) > 1e-12f ? (1.0f / a_dir.y) : 1e30f,
					std::abs(a_dir.z) > 1e-12f ? (1.0f / a_dir.z) : 1e30f);

				float rootEntry = 0.0f;
				float rootExit = 0.0f;
				if (!_nodes[0].bounds.IntersectRayRange(a_orig, invDir, a_tMin, a_tMax, rootEntry, rootExit)) {
					return false;
				}

				std::uint32_t stack[64]{};
				std::uint32_t sp = 0;
				stack[sp++] = 0;

				float farthestT = a_tMin;
				bool  hit = false;

				while (sp > 0) {
					const auto& node = _nodes[stack[--sp]];
					if (node.triCount > 0) {
						const std::uint32_t end = node.leftFirst + node.triCount;
						for (std::uint32_t i = node.leftFirst; i < end; ++i) {
							float t = 0.0f;
							if (IntersectTriangleDoubleSided(a_orig, a_dir, _tris[i], farthestT, a_tMax, t)) {
								farthestT = t;
								hit = true;
							}
						}
						continue;
					}

					const std::uint32_t leftIdx = node.leftFirst;
					const std::uint32_t rightIdx = node.leftFirst + 1;

					float      lEntry = 0.0f, lExit = 0.0f;
					float      rEntry = 0.0f, rExit = 0.0f;
					const bool hitLeft = _nodes[leftIdx].bounds.IntersectRayRange(a_orig, invDir, farthestT, a_tMax, lEntry, lExit);
					const bool hitRight = _nodes[rightIdx].bounds.IntersectRayRange(a_orig, invDir, farthestT, a_tMax, rEntry, rExit);

					if (hitLeft && hitRight) {
						if (lExit > rExit) {
							if (sp < 64) stack[sp++] = rightIdx;
							if (sp < 64) stack[sp++] = leftIdx;
						} else {
							if (sp < 64) stack[sp++] = leftIdx;
							if (sp < 64) stack[sp++] = rightIdx;
						}
					} else if (hitLeft) {
						if (sp < 64) stack[sp++] = leftIdx;
					} else if (hitRight) {
						if (sp < 64) stack[sp++] = rightIdx;
					}
				}

				if (hit) {
					a_outT = farthestT;
				}
				return hit;
			}

		private:
			void BuildRecursive(std::uint32_t a_nodeIdx, std::uint32_t a_first, std::uint32_t a_count)
			{
				AABB nodeBounds;
				AABB centroidBounds;
				for (std::uint32_t i = a_first; i < a_first + a_count; ++i) {
					nodeBounds.Expand(_tris[i].bounds);
					centroidBounds.Expand(_tris[i].centroid);
				}

				_nodes[a_nodeIdx].bounds = nodeBounds;

				if (a_count <= 4) {
					_nodes[a_nodeIdx].leftFirst = a_first;
					_nodes[a_nodeIdx].triCount = a_count;
					return;
				}

				const int axis = centroidBounds.LongestAxis();
				if (centroidBounds.max[axis] - centroidBounds.min[axis] < 1e-6f) {
					_nodes[a_nodeIdx].leftFirst = a_first;
					_nodes[a_nodeIdx].triCount = a_count;
					return;
				}

				const std::uint32_t mid = a_first + (a_count / 2);
				std::nth_element(
					_tris.begin() + a_first,
					_tris.begin() + mid,
					_tris.begin() + a_first + a_count,
					[axis](const Triangle& a_a, const Triangle& a_b) {
						return a_a.centroid[axis] < a_b.centroid[axis];
					});

				const std::uint32_t leftIdx = static_cast<std::uint32_t>(_nodes.size());
				_nodes.emplace_back();
				_nodes.emplace_back();

				_nodes[a_nodeIdx].leftFirst = leftIdx;
				_nodes[a_nodeIdx].triCount = 0;

				BuildRecursive(leftIdx, a_first, mid - a_first);
				BuildRecursive(leftIdx + 1, mid, (a_first + a_count) - mid);
			}

			std::vector<Triangle> _tris;
			std::vector<BVHNode>  _nodes;
		};

		// Built helmet and head trees, keyed by the content hash of their triangles like the fit stages (see FitHasher).
		// Rebuilding the same trees was most of what a fully cached solve still cost.
		FitMemo<HelmetBVH> g_helmetBVHMemo(16);
		FitMemo<HelmetBVH> g_headBVHMemo(16);

		std::shared_ptr<const HelmetBVH> FindOrBuildBVH(
			FitMemo<HelmetBVH>&     a_memo,
			std::uint64_t           a_key,
			std::vector<Triangle>&& a_tris,
			FitCacheStats&          a_cacheStats)
		{
			auto bvh = a_memo.Find(a_key);
			a_cacheStats.Count(bvh != nullptr);
			if (!bvh) {
				HelmetBVH built;
				built.Build(std::move(a_tris));
				bvh = a_memo.Insert(a_key, std::move(built));
			}
			return bvh;
		}

		struct HairBackup
		{
			std::string                            shapeName;
			RE::NiPointer<RE::BSDynamicTriShape>   shapeRef;
			const void*                            dynamicDataPtr{ nullptr };
			std::uint32_t                          vertexCount{ 0 };
			std::vector<RE::NiPoint3>              originalPositions;
			std::vector<float>                     originalW;
			std::vector<std::array<float, 4>>      deformedVec4;
			std::uint32_t                          sentinelIndex{ 0 };
			bool                                   isDeformed{ false };
			bool                                   hasActiveDeformation{ false };

			// Sharing the buffer with a mod that moves the hair (see HairBaseTracking.h).
			bool                             hadMorphBase{ false };     // FaceGen base positions present at capture
			bool                             originalChanged{ false };  // originalPositions was updated: needs a new fit
			HairBase::TakenFit<RE::NiPoint3> takenFit;
		};

		// Tells whether another mod rewrote a partition's vertices after we swapped its vertex buffer. Such a mod (Hair
		// Positioner) writes rawVertexData and uploads it to whatever buffer is in the slot, i.e. over our fit, and it
		// may write the very same values again. So one coordinate is nudged by the smallest step a float can take:
		// invisible, but gone after any rewrite. Put back when the fit is taken off.
		struct RawVertexMark
		{
			RE::BSGraphics::TriShape* triShape{ nullptr };  // null: not marked
			const std::uint8_t*       rawVertexData{ nullptr };
			std::uint32_t             offset{ 0 };
			std::uint32_t             original{ 0 };  // float bits
			std::uint32_t             marked{ 0 };
		};

		// Buffer ownership for the swaps below. A TriShape's vertexBuffer/indexBuffer slot owns one COM reference
		// to the buffer it points at, and the engine Release()s whatever is in the slot when it frees or rebuilds
		// that TriShape. So every swap moves the slot's reference: the replacement gets an AddRef for the slot
		// and the buffer it replaces gets a Release. Separately, each backup owns one reference to both buffers.
		// Without the slot reference, the engine freeing the slot destroyed our buffer while the GPU could still
		// read it, and our own Release() later hit freed memory.
		//
		// The TriShapes are a skin partition's buffData (or the geometry's rendererData), so the backup also holds
		// the owning NiSkinPartition / geometry; the pointers are only dereferenced while their owner still lists them.
		// Despite the name, also holds the weight-locked VB copies of dynamic SMP hair (ApplyCoveredSmpHairLock).
		struct StaticHairVBBackup
		{
			RawVertexMark                          mark;
			std::string                            shapeName;
			RE::NiPointer<RE::BSGeometry>          shapeRef;
			RE::NiPointer<RE::NiSkinPartition>     partitionRef;
			REX::W32::ID3D11Buffer*                origVB{ nullptr };
			REX::W32::ID3D11Buffer*                deformedVB{ nullptr };
			std::vector<RE::BSGraphics::TriShape*> patchedTriShapes;  // only slots that were swapped to deformedVB
		};

		struct HairIBBackup
		{
			std::string                        shapeName;
			RE::NiPointer<RE::BSGeometry>      shapeRef;
			RE::NiPointer<RE::NiSkinPartition> partitionRef;  // null when triShape is the geometry's rendererData
			REX::W32::ID3D11Buffer*            origIB{ nullptr };
			REX::W32::ID3D11Buffer*            culledIB{ nullptr };
			RE::BSGraphics::TriShape*          triShape{ nullptr };
			bool                               swapped{ false };  // the slot was switched to culledIB
		};

		// True while a_td is still owned by the partition (or, without one, is still the geometry's rendererData).
		// If the engine freed or replaced it, it has already released its slot reference and the pointer may dangle.
		bool IsTriShapeStillOwned(
			const RE::BSGraphics::TriShape* a_td,
			const RE::NiSkinPartition*      a_partition,
			const RE::BSGeometry*           a_geom) noexcept
		{
			if (!a_td) {
				return false;
			}
			if (a_partition) {
				const auto*         parts = a_partition->partitions.data();
				const std::uint32_t numParts = parts ? (std::min)(a_partition->numPartitions, 256u) : 0u;
				for (std::uint32_t p = 0; p < numParts; ++p) {
					if (parts[p].buffData == a_td) {
						return true;
					}
				}
				return false;
			}
			return a_geom && a_geom->GetGeometryRuntimeData().rendererData == a_td;
		}

		// Only for a TriShape its owner still lists (IsTriShapeStillOwned).
		bool IsRawVertexMarkIntact(const RawVertexMark& a_mark) noexcept
		{
			if (!a_mark.triShape) {
				return true;
			}
			if (a_mark.triShape->rawVertexData != a_mark.rawVertexData) {
				return false;
			}
			std::uint32_t bits = 0;
			std::memcpy(&bits, a_mark.rawVertexData + a_mark.offset, sizeof(bits));
			return bits == a_mark.marked;
		}

		// a_offset: a float coordinate of some vertex in a_td's raw vertex data.
		RawVertexMark MarkRawVertices(RE::BSGraphics::TriShape* a_td, std::uint32_t a_offset) noexcept
		{
			float value = 0.0f;
			std::memcpy(&value, a_td->rawVertexData + a_offset, sizeof(value));
			if (!std::isfinite(value)) {
				return {};
			}
			const float   nudged = std::nextafter(value, value > 0.0f ? 0.0f : 1.0f);
			RawVertexMark mark;
			mark.triShape = a_td;
			mark.rawVertexData = a_td->rawVertexData;
			mark.offset = a_offset;
			mark.original = std::bit_cast<std::uint32_t>(value);
			mark.marked = std::bit_cast<std::uint32_t>(nudged);
			std::memcpy(a_td->rawVertexData + a_offset, &nudged, sizeof(nudged));
			return mark;
		}

		struct ActorSolverState
		{
			RE::BSFaceGenNiNode*                                        faceNode{ nullptr };
			std::unordered_map<const RE::BSDynamicTriShape*, HairBackup> dynamicBackups;
			std::vector<StaticHairVBBackup>                             staticBackups;
			std::vector<HairIBBackup>                                   ibBackups;
			// The skin partition each static hair piece had at the last solve, to notice another mod replacing it.
			std::vector<std::pair<RE::NiPointer<RE::BSGeometry>, RE::NiPointer<RE::NiSkinPartition>>> solvedPartitions;
			bool                                                        hasActiveDynamicDeformation{ false };
			// Key of everything the applied open-helmet fit was solved from (see ApplyAntiClipping), or 0 when there is
			// none or it was not fully applied. A new solve with the same key and the fit still in place is skipped.
			std::uint64_t appliedFitInputs{ 0 };
		};

		std::shared_mutex                                               g_cacheMutex;
		std::unordered_map<RE::FormID, ActorSolverState>                g_actorStates;
		std::unordered_map<const RE::BSFaceGenNiNode*, RE::FormID>      g_activeFaceNodeToActor;
		std::unordered_map<const RE::BSGraphics::TriShape*, RE::FormID> g_patchedStaticVBToActor;
		std::unordered_map<const RE::BSGraphics::TriShape*, RE::FormID> g_patchedIBToActor;
		std::atomic<std::uint32_t>                                      g_activeDeformationCount{ 0 };
		std::atomic<const RE::BSFaceGenNiNode*>                         g_singleActiveFaceNode{ nullptr };

		// Captured from hooks that only run on the game's main thread; default-constructed until first seen.
		std::atomic<std::thread::id> g_mainThreadId{};
		std::atomic<std::uint32_t>   g_offMainThreadWarnings{ 0 };
		constexpr std::uint32_t      kMaxOffMainThreadWarnings = 20;

		std::mutex                            g_logMutex;
		std::uint64_t                         g_totalSentinelTriggers{ 0 };
		std::uint64_t                         g_summaryTriggerCount{ 0 };
		std::chrono::steady_clock::time_point g_lastSummaryTime = std::chrono::steady_clock::now();
		const char*                           g_lastSummaryHook{ "" };
		float                                 g_lastSummaryDelta{ 0.0f };

		void RefreshActiveFaceNodeIndexLocked()
		{
			g_activeFaceNodeToActor.clear();
			std::uint32_t        activeCount = 0;
			RE::BSFaceGenNiNode* singleNode = nullptr;

			for (auto& [actorID, state] : g_actorStates) {
				bool anyActive = false;
				for (const auto& [_, entry] : state.dynamicBackups) {
					if (entry.hasActiveDeformation) {
						anyActive = true;
						break;
					}
				}
				state.hasActiveDynamicDeformation = anyActive;
				if (anyActive && state.faceNode) {
					g_activeFaceNodeToActor.emplace(state.faceNode, actorID);
					singleNode = state.faceNode;
					++activeCount;
				}
			}

			g_singleActiveFaceNode.store(activeCount == 1 ? singleNode : nullptr, std::memory_order_release);
			g_activeDeformationCount.store(activeCount, std::memory_order_release);
		}

		// A new vertex buffer like a_like, filled from a_raw; the caller owns the returned reference. Null on failure.
		REX::W32::ID3D11Buffer* CreateVertexBufferFromRaw(const std::uint8_t* a_raw, REX::W32::ID3D11Buffer* a_like)
		{
			auto* device = RE::BSGraphics::Renderer::GetDevice();
			if (!device || !a_raw || !a_like) {
				return nullptr;
			}
			REX::W32::D3D11_BUFFER_DESC desc{};
			a_like->GetDesc(&desc);
			desc.usage = REX::W32::D3D11_USAGE_DEFAULT;
			desc.bindFlags = REX::W32::D3D11_BIND_VERTEX_BUFFER;
			desc.cpuAccessFlags = 0;
			desc.miscFlags = 0;
			REX::W32::D3D11_SUBRESOURCE_DATA initData{};
			initData.sysMem = a_raw;
			REX::W32::ID3D11Buffer* buffer = nullptr;
			return device->CreateBuffer(&desc, &initData, &buffer) >= 0 ? buffer : nullptr;
		}

		void RestoreActorStaticHairLocked(
			RE::FormID                                        a_actorID,
			ActorSolverState&                                 a_state,
			std::vector<std::pair<std::string, std::size_t>>& a_outLogs)
		{
			if (!a_state.staticBackups.empty()) {
				WarnIfOffMainThread("RestoreActorStaticHair", a_actorID);
			}
			for (auto& entry : a_state.staticBackups) {
				if (entry.mark.triShape && entry.origVB &&
				    IsTriShapeStillOwned(entry.mark.triShape, entry.partitionRef.get(), entry.shapeRef.get())) {
					if (IsRawVertexMarkIntact(entry.mark)) {
						std::memcpy(entry.mark.triShape->rawVertexData + entry.mark.offset, &entry.mark.original, sizeof(entry.mark.original));
					} else if (entry.mark.triShape->rawVertexData == entry.mark.rawVertexData) {
						// Another mod moved the hair while our buffer was in the slot, so origVB never got the new
						// positions. Hand back a buffer that has them.
						if (auto* current = CreateVertexBufferFromRaw(entry.mark.rawVertexData, entry.origVB)) {
							entry.origVB->Release();
							entry.origVB = current;
						}
					}
				}
				for (auto* td : entry.patchedTriShapes) {
					// Move the slot's reference back to origVB. If the engine replaced or freed this TriShape, it
					// already released the slot's reference on deformedVB, so there is nothing to move.
					if (entry.origVB && entry.deformedVB &&
					    IsTriShapeStillOwned(td, entry.partitionRef.get(), entry.shapeRef.get()) &&
					    td->vertexBuffer == entry.deformedVB) {
						entry.origVB->AddRef();
						td->vertexBuffer = entry.origVB;
						entry.deformedVB->Release();
					}
					if (td) {
						auto it = g_patchedStaticVBToActor.find(td);
						if (it != g_patchedStaticVBToActor.end() && it->second == a_actorID) {
							g_patchedStaticVBToActor.erase(it);
						}
					}
				}
				if (entry.deformedVB) {
					entry.deformedVB->Release();
					entry.deformedVB = nullptr;
				}
				if (entry.origVB) {
					entry.origVB->Release();
					entry.origVB = nullptr;
				}
				a_outLogs.emplace_back(std::move(entry.shapeName), entry.patchedTriShapes.size());
				entry.partitionRef.reset();
				entry.shapeRef.reset();
			}
			a_state.staticBackups.clear();
		}

		void RestoreActorIBsLocked(
			RE::FormID                a_actorID,
			ActorSolverState&         a_state,
			std::vector<std::string>& a_outLogs)
		{
			if (!a_state.ibBackups.empty()) {
				WarnIfOffMainThread("RestoreActorIBs", a_actorID);
			}
			for (auto& entry : a_state.ibBackups) {
				// Move the slot's reference back to origIB. If the engine replaced or freed this TriShape, it
				// already released the slot's reference on culledIB, so there is nothing to move.
				if (entry.swapped && entry.origIB && entry.culledIB &&
				    IsTriShapeStillOwned(entry.triShape, entry.partitionRef.get(), entry.shapeRef.get()) &&
				    entry.triShape->indexBuffer == entry.culledIB) {
					entry.origIB->AddRef();
					entry.triShape->indexBuffer = entry.origIB;
					entry.culledIB->Release();
				}
				if (entry.triShape) {
					auto it = g_patchedIBToActor.find(entry.triShape);
					if (it != g_patchedIBToActor.end() && it->second == a_actorID) {
						g_patchedIBToActor.erase(it);
					}
				}
				if (entry.culledIB) {
					entry.culledIB->Release();
					entry.culledIB = nullptr;
				}
				if (entry.origIB) {
					entry.origIB->Release();
					entry.origIB = nullptr;
				}
				if (!entry.shapeName.empty()) {
					a_outLogs.push_back(std::move(entry.shapeName));
				}
				entry.partitionRef.reset();
				entry.shapeRef.reset();
			}
			a_state.ibBackups.clear();
		}

		// True while every vertex and index buffer the fit swapped in is still in its slot, on the skin partition the
		// geometry is using, and not written over by another mod.
		bool AreSwappedBuffersIntactLocked(const ActorSolverState& a_state)
		{
			const auto onSamePartition = [](const RE::BSGeometry* a_geom, const RE::NiSkinPartition* a_partition) {
				if (!a_partition) {
					return true;  // the buffers are the geometry's rendererData, checked by IsTriShapeStillOwned
				}
				const auto* skinInst = a_geom->GetGeometryRuntimeData().skinInstance.get();
				return skinInst && skinInst->skinPartition.get() == a_partition;
			};
			for (const auto& entry : a_state.staticBackups) {
				const auto* geom = entry.shapeRef.get();
				if (!geom || !entry.deformedVB || !onSamePartition(geom, entry.partitionRef.get())) {
					return false;
				}
				for (const auto* td : entry.patchedTriShapes) {
					if (!IsTriShapeStillOwned(td, entry.partitionRef.get(), geom) || td->vertexBuffer != entry.deformedVB) {
						return false;
					}
				}
				if (entry.mark.triShape &&
				    (!IsTriShapeStillOwned(entry.mark.triShape, entry.partitionRef.get(), geom) || !IsRawVertexMarkIntact(entry.mark))) {
					return false;
				}
			}
			for (const auto& entry : a_state.ibBackups) {
				if (!entry.swapped) {
					continue;
				}
				const auto* geom = entry.shapeRef.get();
				if (!geom || !entry.culledIB || !onSamePartition(geom, entry.partitionRef.get()) ||
				    !IsTriShapeStillOwned(entry.triShape, entry.partitionRef.get(), geom) ||
				    entry.triShape->indexBuffer != entry.culledIB) {
					return false;
				}
			}
			return true;
		}

		// True while the fit recorded in a_state is still on this hair: each dynamic shape keeps the data block the fit
		// was written to (the sentinel rewrites it if the engine overwrites it), and the swapped buffers are in place.
		bool IsAppliedFitIntactLocked(
			const ActorSolverState&                    a_state,
			const std::vector<RE::BSDynamicTriShape*>& a_dynamicHairShapes)
		{
			for (auto* shape : a_dynamicHairShapes) {
				if (!shape || IsCollisionProxyGeometry(shape)) {
					continue;
				}
				const auto it = a_state.dynamicBackups.find(shape);
				if (it == a_state.dynamicBackups.end() ||
				    it->second.shapeRef.get() != shape ||
				    it->second.originalChanged ||
				    it->second.dynamicDataPtr != shape->GetDynamicTrishapeRuntimeData().dynamicData ||
				    it->second.vertexCount != shape->GetTrishapeRuntimeData().vertexCount) {
					return false;
				}
			}
			return AreSwappedBuffersIntactLocked(a_state);
		}

		bool IsAttachedUnderNode(const RE::NiNode* a_root, const RE::NiAVObject* a_target, int a_depth = 0) noexcept
		{
			if (!a_root || !a_target || a_depth > 4) {
				return false;
			}
			for (const auto& child : a_root->GetChildren()) {
				const auto* obj = child.get();
				if (!obj) {
					continue;
				}
				if (obj == a_target) {
					return true;
				}
				if (const auto* childNode = const_cast<RE::NiAVObject*>(obj)->AsNode()) {
					if (IsAttachedUnderNode(childNode, a_target, a_depth + 1)) {
						return true;
					}
				}
			}
			return false;
		}

		// a_outIndex receives the head bone's position in the skin instance's bone list, which is also how the vertex
		// data's bone indices number the bones (FSMP reads SMP hair weights the same way).
		bool FindHeadBoneSkinToBone(RE::BSGeometry* a_geom, RE::NiTransform& a_outSkinToBone, std::uint32_t* a_outIndex = nullptr)
		{
			if (!a_geom) {
				return false;
			}

			const auto* skinInst = a_geom->GetGeometryRuntimeData().skinInstance.get();
			const auto* skinData = skinInst ? skinInst->skinData.get() : nullptr;
			if (!skinInst || !skinData || !skinInst->bones) {
				return false;
			}

			const std::uint32_t boneCount = skinData->GetBoneCount();
			if (boneCount == 0 || boneCount >= 1024) {
				return false;
			}

			for (std::uint32_t i = 0; i < boneCount; ++i) {
				const auto* bone = skinInst->bones[i];
				if (bone && bone->name == "NPC Head [Head]") {
					a_outSkinToBone = skinData->GetBoneDataSkinToBone(i);
					if (a_outIndex) {
						*a_outIndex = i;
					}
					return true;
				}
			}

			return false;
		}

		std::uint32_t ComputePositionByteWidth(RE::BSGraphics::VertexDesc& a_vdesc, std::uint32_t a_stride)
		{
			using Attr = RE::BSGraphics::Vertex::Attribute;
			const std::uint32_t posOff = a_vdesc.GetAttributeOffset(Attr::VA_POSITION);
			std::uint32_t       nextOff = a_stride;

			constexpr std::array<Attr, 7> kOtherAttrs{
				Attr::VA_TEXCOORD0,
				Attr::VA_TEXCOORD1,
				Attr::VA_NORMAL,
				Attr::VA_BINORMAL,
				Attr::VA_COLOR,
				Attr::VA_SKINNING,
				Attr::VA_EYEDATA
			};

			for (const auto attr : kOtherAttrs) {
				const std::uint32_t off = a_vdesc.GetAttributeOffset(attr);
				if (off > posOff && off < nextOff) {
					nextOff = off;
				}
			}

			return (nextOff > posOff) ? (nextOff - posOff) : 0u;
		}

		// Returns a_idxCount shape-global vertex indices for one skin partition, or an empty vector when
		// they cannot be derived safely. rawIndexData is the GPU index data itself (already global). The
		// NiSkinPartition triList is partition-local and must go through vertexMap; it is only treated as
		// already-global when some index is outside the partition's local range. Every derived index is
		// bounds-checked against a_vertCount, the vertex count of the shape's vertex buffer.
		std::vector<std::uint16_t> BuildGlobalPartitionIndices(
			const std::uint16_t* a_rawIndexData,
			const std::uint16_t* a_triList,
			const std::uint16_t* a_vertexMap,
			std::uint32_t        a_partVerts,
			std::uint32_t        a_idxCount,
			std::uint32_t        a_vertCount)
		{
			std::vector<std::uint16_t> out;
			if (a_idxCount == 0) {
				return out;
			}

			if (a_rawIndexData) {
				out.assign(a_rawIndexData, a_rawIndexData + a_idxCount);
				return out;
			}

			if (!a_triList || a_vertCount == 0) {
				return out;
			}

			bool isLocal = a_vertexMap != nullptr && a_partVerts > 0;
			if (isLocal) {
				for (std::uint32_t k = 0; k < a_idxCount; ++k) {
					if (a_triList[k] >= a_partVerts) {
						isLocal = false;
						break;
					}
				}
			}

			out.resize(a_idxCount);
			for (std::uint32_t k = 0; k < a_idxCount; ++k) {
				const std::uint16_t idx = isLocal ? a_vertexMap[a_triList[k]] : a_triList[k];
				if (idx >= a_vertCount) {
					out.clear();
					return out;
				}
				out[k] = idx;
			}
			return out;
		}

		void ExtractShapeTriangles(
			RE::BSGeometry*                                      a_geom,
			const RE::NiTransform&                               a_skinToHeadBone,
			bool                                                 a_filterBodySlotTriangles,
			std::unordered_set<const RE::BSGraphics::TriShape*>& a_seenTriShapes,
			std::vector<Triangle>&                               a_outTris,
			AABB&                                                a_outAABB)
		{
			const auto* skinInst = a_geom->GetGeometryRuntimeData().skinInstance.get();
			const auto* skinPart = skinInst ? skinInst->skinPartition.get() : nullptr;
			if (!skinPart || !skinPart->partitions.data() || skinPart->numPartitions == 0) {
				return;
			}

			const auto*         parts = skinPart->partitions.data();
			const std::uint32_t numParts = (std::min)(skinPart->numPartitions, 256u);

			for (std::uint32_t p = 0; p < numParts; ++p) {
				const auto& part = parts[p];
				auto*       td = part.buffData;
				if (!td || !a_seenTriShapes.insert(td).second) {
					continue;
				}

				if (!td->rawVertexData) {
					logs::warn(
						"  [HelmetExtract] '{}' part[{}] has rawVertexData=null — skipping",
						SafeStr(a_geom->name.c_str()),
						p);
					continue;
				}

				auto          vdesc = td->vertexDesc;
				std::uint32_t actualStride = vdesc.GetSize();
				std::uint32_t vbBytes = 0;
				if (td->vertexBuffer) {
					REX::W32::D3D11_BUFFER_DESC vbDesc{};
					td->vertexBuffer->GetDesc(&vbDesc);
					vbBytes = vbDesc.byteWidth;
				}

				std::uint32_t vertCount = skinPart->vertexCount > 0 ? skinPart->vertexCount : static_cast<std::uint32_t>(part.vertices);
				if (vertCount == 0 && actualStride > 0 && vbBytes > 0) {
					vertCount = vbBytes / actualStride;
				}
				if (vertCount > 0 && vbBytes > 0 && (vbBytes % vertCount) == 0) {
					actualStride = vbBytes / vertCount;
				}

				if (vertCount == 0 || actualStride < 6) {
					continue;
				}

				const std::uint32_t posOff = vdesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_POSITION);
				const std::uint32_t posByteWidth = ComputePositionByteWidth(vdesc, actualStride);
				const bool          isFloatPos =
					vdesc.HasFlag(RE::BSGraphics::Vertex::VF_FULLPREC) ||
					vdesc.HasFlag(RE::BSGraphics::Vertex::VF_SKINNED) ||
					posByteWidth >= 12;

				if ((isFloatPos && posOff + 12 > actualStride) || (!isFloatPos && posOff + 6 > actualStride)) {
					logs::warn(
						"  [HelmetExtract] '{}' invalid vertex layout stride={} posOff={} isFloat={}",
						SafeStr(a_geom->name.c_str()),
						actualStride,
						posOff,
						isFloatPos);
					continue;
				}

				std::uint32_t triCount = part.triangles;
				if (td->rawIndexData && td->indexBuffer) {
					REX::W32::D3D11_BUFFER_DESC ibDesc{};
					td->indexBuffer->GetDesc(&ibDesc);
					if (ibDesc.byteWidth >= 6) {
						triCount = ibDesc.byteWidth / (sizeof(std::uint16_t) * 3);
					}
				}

				// triList is partition-local; map it to the shape-global indices headVerts is built from.
				const std::vector<std::uint16_t> partIndices = BuildGlobalPartitionIndices(
					td->rawIndexData,
					part.triList,
					part.vertexMap,
					part.vertices,
					triCount * 3u,
					vertCount);
				if (triCount == 0 || partIndices.size() != static_cast<std::size_t>(triCount) * 3u) {
					continue;
				}
				const std::uint16_t* idxPtr = partIndices.data();

				std::vector<RE::NiPoint3> headVerts(vertCount);
				std::vector<bool>         validVert(vertCount, false);
				const auto*               vtxBase = td->rawVertexData;

				for (std::uint32_t v = 0; v < vertCount; ++v) {
					const auto* vp = vtxBase + static_cast<std::size_t>(v) * actualStride + posOff;
					float       x = 0.0f, y = 0.0f, z = 0.0f;
					if (isFloatPos) {
						std::memcpy(&x, vp + 0, sizeof(float));
						std::memcpy(&y, vp + 4, sizeof(float));
						std::memcpy(&z, vp + 8, sizeof(float));
					} else {
						std::uint16_t hx = 0, hy = 0, hz = 0;
						std::memcpy(&hx, vp + 0, sizeof(std::uint16_t));
						std::memcpy(&hy, vp + 2, sizeof(std::uint16_t));
						std::memcpy(&hz, vp + 4, sizeof(std::uint16_t));
						x = HalfToFloat(hx);
						y = HalfToFloat(hy);
						z = HalfToFloat(hz);
					}

					if (std::isfinite(x) && std::isfinite(y) && std::isfinite(z)) {
						headVerts[v] = a_skinToHeadBone * RE::NiPoint3(x, y, z);
						validVert[v] = true;
					}
				}

				std::uint32_t addedTris = 0;
				for (std::uint32_t t = 0; t < triCount; ++t) {
					const std::uint16_t i0 = idxPtr[t * 3 + 0];
					const std::uint16_t i1 = idxPtr[t * 3 + 1];
					const std::uint16_t i2 = idxPtr[t * 3 + 2];
					if (i0 >= vertCount || i1 >= vertCount || i2 >= vertCount) {
						continue;
					}
					if (!validVert[i0] || !validVert[i1] || !validVert[i2]) {
						continue;
					}

					const auto& p0 = headVerts[i0];
					const auto& p1 = headVerts[i1];
					const auto& p2 = headVerts[i2];
					if (a_filterBodySlotTriangles &&
					    p0.z < -24.0f && p1.z < -24.0f && p2.z < -24.0f) {
						continue;
					}
					if ((p1 - p0).Cross(p2 - p0).SqrLength() < 1e-10f) {
						continue;
					}

					Triangle tri;
					tri.v0 = p0;
					tri.v1 = p1;
					tri.v2 = p2;
					tri.centroid = RE::NiPoint3(
						(p0.x + p1.x + p2.x) * (1.0f / 3.0f),
						(p0.y + p1.y + p2.y) * (1.0f / 3.0f),
						(p0.z + p1.z + p2.z) * (1.0f / 3.0f));
					tri.bounds.Expand(p0);
					tri.bounds.Expand(p1);
					tri.bounds.Expand(p2);

					a_outAABB.Expand(tri.bounds);
					a_outTris.push_back(tri);
					++addedTris;
				}

				if (Settings::IsDebugLogging()) {
					logs::info(
						"  [HelmetExtract] '{}' part[{}] verts={} trisAdded={}/{} stride={} posOff={} posBytes={} floatPos={} v0Head=({:.2f}, {:.2f}, {:.2f})",
						SafeStr(a_geom->name.c_str()),
						p,
						vertCount,
						addedTris,
						triCount,
						actualStride,
						posOff,
						posByteWidth,
						isFloatPos,
						headVerts[0].x,
						headVerts[0].y,
						headVerts[0].z);
				}
			}
		}

		// Leaves out see-through effect layers, such as the shadow behind the eye holes of the male Iron Helmet: they do not
		// hold the hair in, and it shows through them. A headgear made of nothing else is used as it is.
		std::vector<Triangle> ExtractHelmetTrianglesInHeadSpace(
			RE::Actor*         a_actor,
			RE::TESObjectARMO* a_openHeadgear,
			bool               a_filterBodySlotTriangles,
			AABB&              a_outHelmetAABB,
			bool&              a_outReshaped)
		{
			std::vector<Triangle> tris;
			std::vector<Triangle> effectTris;
			AABB                  effectAABB;
			a_outReshaped = false;
			if (!a_actor || !a_openHeadgear) {
				return tris;
			}

			const auto& biped = a_actor->GetBiped(false);
			if (!biped) {
				return tris;
			}

			std::unordered_set<const RE::NiAVObject*>           seenClones;
			std::unordered_set<const RE::BSGraphics::TriShape*> seenTriShapes;

			for (std::uint32_t i = 0; i < RE::BIPED_OBJECTS::kEditorTotal; ++i) {
				const auto& bipObj = biped->objects[i];
				if (bipObj.item != a_openHeadgear || !bipObj.partClone) {
					continue;
				}

				auto* clone = bipObj.partClone.get();
				if (!seenClones.insert(clone).second) {
					continue;
				}

				RE::BSVisit::TraverseScenegraphGeometries(clone, [&](RE::BSGeometry* a_geom) {
					if (!a_geom || a_geom->GetAppCulled()) {
						return RE::BSVisit::BSVisitControl::kContinue;
					}

					RE::NiTransform skinToHeadBone;
					if (!FindHeadBoneSkinToBone(a_geom, skinToHeadBone)) {
						if (Settings::IsDebugLogging()) {
							logs::info(
								"  [HelmetExtract] '{}' has no 'NPC Head [Head]' bone — skipping",
								SafeStr(a_geom->name.c_str()));
						}
						return RE::BSVisit::BSVisitControl::kContinue;
					}

					// Weapon and Armor Destruction shows a copy of the mesh data with vertices added, but leaves the partitions'
					// own counts as they were. In a mesh as it was made, every vertex belongs to at least one partition.
					const auto* skinInst = a_geom->GetGeometryRuntimeData().skinInstance.get();
					if (const auto* skinPart = skinInst ? skinInst->skinPartition.get() : nullptr; skinPart && skinPart->partitions.data()) {
						std::uint32_t partitionVerts = 0;
						for (std::uint32_t p = 0; p < (std::min)(skinPart->numPartitions, 256u); ++p) {
							partitionVerts += skinPart->partitions[p].vertices;
						}
						a_outReshaped = a_outReshaped || skinPart->vertexCount > partitionVerts;
					}

					const bool isEffect = netimmerse_cast<RE::BSEffectShaderProperty*>(a_geom->GetGeometryRuntimeData().shaderProperty.get()) != nullptr;
					ExtractShapeTriangles(
						a_geom,
						skinToHeadBone,
						a_filterBodySlotTriangles,
						seenTriShapes,
						isEffect ? effectTris : tris,
						isEffect ? effectAABB : a_outHelmetAABB);
					return RE::BSVisit::BSVisitControl::kContinue;
				});
			}

			if (tris.empty() && !effectTris.empty()) {
				a_outHelmetAABB = effectAABB;
				return effectTris;
			}
			return tris;
		}

		// True when the headgear takes the slot the actor's race keeps its head in: the game then draws no head.
		bool HidesHead(RE::Actor* a_actor, const RE::TESObjectARMO* a_headgear)
		{
			const auto*         race = a_actor->GetRace();
			const auto&         biped = a_actor->GetBiped(false);
			const std::uint32_t slot = race ? race->data.headObject.underlying() : static_cast<std::uint32_t>(RE::BIPED_OBJECTS::kHead);
			return biped && slot < RE::BIPED_OBJECTS::kEditorTotal && biped->objects[slot].item == a_headgear;
		}

		bool ContainsCaseInsensitive(std::string_view a_haystack, std::string_view a_needle)
		{
			if (a_needle.empty() || a_haystack.size() < a_needle.size()) {
				return false;
			}
			const auto it = std::search(
				a_haystack.begin(),
				a_haystack.end(),
				a_needle.begin(),
				a_needle.end(),
				[](char a_c1, char a_c2) {
					return std::tolower(static_cast<unsigned char>(a_c1)) ==
					       std::tolower(static_cast<unsigned char>(a_c2));
				});
			return it != a_haystack.end();
		}

		// FaceGen's un-animated base shape of a head part (its "FOD" extra data), or null when it has none. The live
		// dynamicData is this base plus the current expression, phoneme and blink morphs, which mods such as Conditional
		// Expressions Extended or Expressive Facial Animation keep changing.
		const RE::NiPoint3* FindFaceGenBasePositions(RE::BSDynamicTriShape* a_shape, std::uint32_t a_vertCount)
		{
			if (!a_shape) {
				return nullptr;
			}
			const RE::BSFixedString key("FOD");
			auto*                   base = netimmerse_cast<RE::BSFaceGenBaseMorphExtraData*>(a_shape->GetExtraData(key));
			if (!base || !base->vertexData || base->modelVertexCount < a_vertCount) {
				return nullptr;
			}
			return base->vertexData;
		}

		// a_outHeadBVH is never null (an empty tree when no head mesh is found). a_outHeadHash covers the head triangles
		// the tree was built from, for the solve's scene key.
		RE::NiPoint3 BuildHeadContextInHeadSpace(
			RE::Actor*                        a_actor,
			RE::BSFaceGenNiNode*              a_faceNode,
			const AABB&                       a_helmetAABB,
			std::shared_ptr<const HelmetBVH>& a_outHeadBVH,
			std::uint64_t&                    a_outHeadHash,
			FitCacheStats&                    a_cacheStats,
			std::size_t&                      a_outHeadTriCount,
			AABB*                             a_outHeadAABB = nullptr)
		{
			static const auto kEmptyBVH = std::make_shared<const HelmetBVH>();
			a_outHeadBVH = kEmptyBVH;
			a_outHeadHash = 0;
			a_outHeadTriCount = 0;
			RE::BSDynamicTriShape* headShape = nullptr;

			if (a_actor && a_faceNode) {
				if (auto* npc = a_actor->GetActorBase()) {
					auto* facePart = npc->GetCurrentHeadPartByType(RE::BGSHeadPart::HeadPartType::kFace);
					if (!facePart) {
						facePart = npc->GetHeadPartByType(RE::BGSHeadPart::HeadPartType::kFace);
					}
					if (facePart) {
						if (auto* obj = a_faceNode->GetObjectByName(facePart->formEditorID)) {
							headShape = obj->AsDynamicTriShape();
						}
					}
				}

				if (!headShape) {
					for (const auto& child : a_faceNode->GetChildren()) {
						if (!child) {
							continue;
						}
						if (auto* dyn = child->AsDynamicTriShape()) {
							if (ContainsCaseInsensitive(SafeStr(dyn->name.c_str()), "Head")) {
								headShape = dyn;
								break;
							}
						}
					}
				}
			}

			if (headShape) {
				RE::NiTransform skinToHeadBone;
				if (FindHeadBoneSkinToBone(headShape, skinToHeadBone)) {
					const auto                vertCount = headShape->GetTrishapeRuntimeData().vertexCount;
					auto&                     dynData = headShape->GetDynamicTrishapeRuntimeData();
					AABB                      headAABB;
					std::vector<RE::NiPoint3> headVerts;
					std::vector<bool>         validVert;
					const char*               headSource = "live mesh (no FaceGen base)";
					std::uint32_t             baseMatched = 0;

					{
						RE::BSSpinLockGuard locker(dynData.lock);
						if (dynData.dynamicData && vertCount > 0 &&
						    dynData.dataSize >= static_cast<std::uint32_t>(vertCount) * 16u) {
							headVerts.resize(vertCount);
							validVert.resize(vertCount, false);
							const auto* floats = static_cast<const float*>(dynData.dynamicData);

							// Fit against the neutral face, so the fit (and its cache key) no longer depends on the
							// expression the character pulls at that moment. Expressions never move the scalp, the back
							// of the head or the neck, so most of the base must equal the live mesh exactly; if it does
							// not, the base is not what this assumes and the live mesh is used as before.
							const RE::NiPoint3* base = FindFaceGenBasePositions(headShape, vertCount);
							if (base) {
								constexpr float kSameVertexSq = 0.01f * 0.01f;
								for (std::uint16_t i = 0; i < vertCount; ++i) {
									const float dx = base[i].x - floats[i * 4 + 0];
									const float dy = base[i].y - floats[i * 4 + 1];
									const float dz = base[i].z - floats[i * 4 + 2];
									baseMatched += (dx * dx + dy * dy + dz * dz) <= kSameVertexSq;
								}
								if (baseMatched * 5u >= vertCount) {
									headSource = "FaceGen base";
								} else {
									headSource = "live mesh (FaceGen base does not match it)";
									base = nullptr;
								}
							}

							for (std::uint16_t i = 0; i < vertCount; ++i) {
								const float x = base ? base[i].x : floats[i * 4 + 0];
								const float y = base ? base[i].y : floats[i * 4 + 1];
								const float z = base ? base[i].z : floats[i * 4 + 2];
								if (std::isfinite(x) && std::isfinite(y) && std::isfinite(z)) {
									const RE::NiPoint3 pHead = skinToHeadBone * RE::NiPoint3(x, y, z);
									headVerts[i] = pHead;
									validVert[i] = true;
									headAABB.Expand(pHead);
								}
							}
						}
					}

					if (!headVerts.empty()) {
						std::vector<Triangle>                               headTris;
						std::unordered_set<const RE::BSGraphics::TriShape*> seenHeadTD;

						const auto appendHeadTriangles = [&](
															 const RE::BSGraphics::TriShape* a_td,
															 const std::uint16_t*            a_triList,
															 const std::uint16_t*            a_vertexMap,
															 std::uint16_t                   a_partVerts,
															 std::uint16_t                   a_partTris) {
							if (!a_td || !seenHeadTD.insert(a_td).second) {
								return;
							}

							const std::uint16_t* idxPtr = nullptr;
							std::uint32_t        triCount = a_partTris;
							bool                 useVertexMap = false;

							if (a_td->rawIndexData) {
								idxPtr = a_td->rawIndexData;
								if (a_td->indexBuffer) {
									REX::W32::D3D11_BUFFER_DESC ibDesc{};
									reinterpret_cast<REX::W32::ID3D11Buffer*>(a_td->indexBuffer)->GetDesc(&ibDesc);
									if (ibDesc.byteWidth >= 6) {
										triCount = ibDesc.byteWidth / (sizeof(std::uint16_t) * 3);
									}
								}
							} else if (a_triList && a_partTris > 0) {
								idxPtr = a_triList;
								if (a_vertexMap && a_partVerts > 0 && headVerts.size() > a_partVerts) {
									bool allInPart = true;
									for (std::uint32_t k = 0; k < static_cast<std::uint32_t>(a_partTris) * 3u; ++k) {
										if (idxPtr[k] >= a_partVerts) {
											allInPart = false;
											break;
										}
									}
									useVertexMap = allInPart;
								}
							}

							if (!idxPtr || triCount == 0) {
								return;
							}

							for (std::uint32_t t = 0; t < triCount; ++t) {
								const std::uint16_t r0 = idxPtr[t * 3 + 0];
								const std::uint16_t r1 = idxPtr[t * 3 + 1];
								const std::uint16_t r2 = idxPtr[t * 3 + 2];
								const std::uint16_t i0 = useVertexMap ? a_vertexMap[r0] : r0;
								const std::uint16_t i1 = useVertexMap ? a_vertexMap[r1] : r1;
								const std::uint16_t i2 = useVertexMap ? a_vertexMap[r2] : r2;
								if (i0 >= headVerts.size() || i1 >= headVerts.size() || i2 >= headVerts.size()) {
									continue;
								}
								if (!validVert[i0] || !validVert[i1] || !validVert[i2]) {
									continue;
								}

								const auto& p0 = headVerts[i0];
								const auto& p1 = headVerts[i1];
								const auto& p2 = headVerts[i2];
								if ((p1 - p0).Cross(p2 - p0).SqrLength() < 1e-10f) {
									continue;
								}

								Triangle tri;
								tri.v0 = p0;
								tri.v1 = p1;
								tri.v2 = p2;
								tri.centroid = RE::NiPoint3(
									(p0.x + p1.x + p2.x) * (1.0f / 3.0f),
									(p0.y + p1.y + p2.y) * (1.0f / 3.0f),
									(p0.z + p1.z + p2.z) * (1.0f / 3.0f));
								tri.bounds.Expand(p0);
								tri.bounds.Expand(p1);
								tri.bounds.Expand(p2);
								headTris.push_back(tri);
							}
						};

						const auto& geomData = headShape->GetGeometryRuntimeData();
						const auto* skinInst = geomData.skinInstance.get();
						const auto* skinPart = skinInst ? skinInst->skinPartition.get() : nullptr;
						if (skinPart && skinPart->partitions.data() && skinPart->numPartitions > 0) {
							const auto*         parts = skinPart->partitions.data();
							const std::uint32_t numParts = (std::min)(skinPart->numPartitions, 256u);
							for (std::uint32_t p = 0; p < numParts; ++p) {
								const auto& part = parts[p];
								appendHeadTriangles(part.buffData, part.triList, part.vertexMap, part.vertices, part.triangles);
							}
						}
						if (geomData.rendererData) {
							const auto& tsData = headShape->GetTrishapeRuntimeData();
							appendHeadTriangles(geomData.rendererData, nullptr, nullptr, tsData.vertexCount, tsData.triangleCount);
						}

						a_outHeadTriCount = headTris.size();
						a_outHeadHash = FitHasher().Vector(headTris).Finish();
						a_outHeadBVH = FindOrBuildBVH(g_headBVHMemo, a_outHeadHash, std::move(headTris), a_cacheStats);
					}

					if (headAABB.IsValid()) {
						if (a_outHeadAABB) {
							*a_outHeadAABB = headAABB;
						}
						const RE::NiPoint3 origin(
							0.5f * (headAABB.min.x + headAABB.max.x),
							0.5f * (headAABB.min.y + headAABB.max.y),
							headAABB.min.z + 0.55f * (headAABB.max.z - headAABB.min.z));
						if (Settings::IsDebugLogging()) {
							logs::info(
								"  [HairSolver] Skull origin O=({:.3f}, {:.3f}, {:.3f}) from '{}' headTris={} headBoneSpaceAABB min=({:.2f}, {:.2f}, {:.2f}) max=({:.2f}, {:.2f}, {:.2f}) | head from {} (base equals live on {}/{} verts)",
								origin.x, origin.y, origin.z,
								SafeStr(headShape->name.c_str()),
								a_outHeadTriCount,
								headAABB.min.x, headAABB.min.y, headAABB.min.z,
								headAABB.max.x, headAABB.max.y, headAABB.max.z,
								headSource,
								baseMatched,
								vertCount);
						}
						return origin;
					}
				}
			}

			const RE::NiPoint3 fallback = a_helmetAABB.IsValid() ? a_helmetAABB.Centroid() : RE::NiPoint3(0.0f, 0.0f, 0.0f);
			logs::warn(
				"  [HairSolver] Head mesh not found; using helmet AABB centroid fallback O=({:.3f}, {:.3f}, {:.3f})",
				fallback.x, fallback.y, fallback.z);
			return fallback;
		}

		bool IsPhysicsBoneName(std::string_view a_name)
		{
			if (a_name.empty()) {
				return false;
			}
			if (ContainsCaseInsensitive(a_name, "hdt")) {
				return true;
			}
			return !ContainsCaseInsensitive(a_name, "Head") &&
			       !ContainsCaseInsensitive(a_name, "Neck") &&
			       !ContainsCaseInsensitive(a_name, "Spine") &&
			       !ContainsCaseInsensitive(a_name, "Clavicle") &&
			       !ContainsCaseInsensitive(a_name, "Root") &&
			       !ContainsCaseInsensitive(a_name, "Pelvis") &&
			       !ContainsCaseInsensitive(a_name, "COM") &&
			       !ContainsCaseInsensitive(a_name, "Chest") &&
			       !ContainsCaseInsensitive(a_name, "UpperArm") &&
			       !ContainsCaseInsensitive(a_name, "Breast");
		}

		bool HasSmpPhysicsBones(RE::BSGeometry* a_geom)
		{
			if (!a_geom) {
				return false;
			}
			const auto* skinInst = a_geom->GetGeometryRuntimeData().skinInstance.get();
			const auto* skinData = skinInst ? skinInst->skinData.get() : nullptr;
			if (!skinInst || !skinData || !skinInst->bones) {
				return false;
			}
			const std::uint32_t boneCount = (std::min)(skinData->GetBoneCount(), 1024u);
			for (std::uint32_t i = 0; i < boneCount; ++i) {
				const auto* bone = skinInst->bones[i];
				if (bone && IsPhysicsBoneName(bone->name.c_str())) {
					return true;
				}
			}
			return false;
		}

		struct AzimuthalRimProfile
		{
			static constexpr std::size_t kBins = 180;
			std::array<float, kBins>     rimZ{};
			std::array<float, kBins>     rimT{};
			std::array<bool, kBins>      hasRim{};
			bool                         valid{ false };
			bool                         hood{ false };  // fitted as a hood, which has no rim
		};

		std::size_t AzimuthToBin(float a_dx, float a_dy) noexcept
		{
			constexpr float kTwoPi = 6.28318530717958647692f;
			float           angle = std::atan2(a_dy, a_dx);
			if (angle < 0.0f) {
				angle += kTwoPi;
			}
			const float scaled = angle * (static_cast<float>(AzimuthalRimProfile::kBins) / kTwoPi);
			auto        bin = static_cast<std::size_t>(scaled);
			if (bin >= AzimuthalRimProfile::kBins) {
				bin = AzimuthalRimProfile::kBins - 1;
			}
			return bin;
		}

		// Where the helmet shell crosses the rays EvaluateVertexPush casts, sampled per azimuth bin and row. Rows
		// below the skull origin are horizontal rays at a height (helmet bottom up to the origin); rows above it
		// rise from the origin at a fixed elevation step. CloseEarOpenings can then close over narrow openings at the
		// sides of the helmet, such as the ear slot between a cheek guard and the back of the helmet.
		struct HelmetCoverGrid
		{
			static constexpr std::size_t kBins = AzimuthalRimProfile::kBins;
			static constexpr std::size_t kCylinderRows = 28;
			static constexpr std::size_t kSphereRows = 24;  // top row at 60 degrees
			static constexpr std::size_t kCrownRows = 35;   // top row at 87.5 degrees (see FindBrokenShellEdge)
			static constexpr float       kSphereStep = 2.5f * 0.01745329251994329577f;
			static constexpr float       kTwoPi = 6.28318530717958647692f;

			enum class Cell : std::uint8_t
			{
				kOpen,
				kShell,         // the ray hits the helmet
				kClosedOpening  // the ray leaves through an ear opening; t is the surface closing it
			};

			std::size_t        cylinderRows{ 0 };  // 0 when the helmet does not reach below the skull origin
			std::size_t        rows{ 0 };
			float              zMin{ 0.0f };
			float              zStep{ 0.0f };
			std::vector<Cell>  cells;  // rows * kBins, row-major
			std::vector<float> t;      // distance along the cell's ray to the shell or the closing surface
			std::uint32_t      closedGaps{ 0 };
			std::uint32_t      closedCells{ 0 };
			// Per cell, 1 in an opening with metal all around, such as an eye hole; empty without any (see FindOpeningEdge).
			std::vector<std::uint8_t> enclosed;

			// Row cylinderRows - 1 (at the origin's height) is also the sphere's 0-degree row.
			[[nodiscard]] std::size_t SphereBaseRow() const noexcept { return cylinderRows > 0 ? cylinderRows - 1 : 0; }
			[[nodiscard]] std::size_t Index(std::size_t a_row, std::size_t a_bin) const noexcept { return a_row * kBins + a_bin; }

			void CellRay(std::size_t a_row, std::size_t a_bin, const RE::NiPoint3& a_origin, RE::NiPoint3& a_outOrig, RE::NiPoint3& a_outDir) const noexcept
			{
				const float angle = (static_cast<float>(a_bin) + 0.5f) * (kTwoPi / static_cast<float>(kBins));
				if (a_row < cylinderRows) {
					a_outOrig = RE::NiPoint3(a_origin.x, a_origin.y, zMin + static_cast<float>(a_row) * zStep);
					a_outDir = RE::NiPoint3(std::cos(angle), std::sin(angle), 0.0f);
				} else {
					const float elev = static_cast<float>(a_row - SphereBaseRow()) * kSphereStep;
					a_outOrig = a_origin;
					a_outDir = RE::NiPoint3(std::cos(angle) * std::cos(elev), std::sin(angle) * std::cos(elev), std::sin(elev));
				}
			}

			// Row coordinate of the push ray through a_vHead (see EvaluateVertexPush), or false outside the grid.
			[[nodiscard]] bool FractionalRow(const RE::NiPoint3& a_vHead, const RE::NiPoint3& a_origin, float& a_outRow) const noexcept
			{
				if (rows == 0) {
					return false;
				}
				if (a_vHead.z <= a_origin.z && cylinderRows > 0) {
					a_outRow = (a_vHead.z - zMin) / zStep;
				} else {
					const float dx = a_vHead.x - a_origin.x;
					const float dy = a_vHead.y - a_origin.y;
					const float elev = std::atan2(a_vHead.z - a_origin.z, std::sqrt(dx * dx + dy * dy));
					a_outRow = static_cast<float>(SphereBaseRow()) + elev / kSphereStep;
				}
				return a_outRow >= 0.0f && a_outRow <= static_cast<float>(rows - 1);
			}

			// True when the cell the push ray through a_vHead passes is set in a_flags (one per cell, or empty).
			[[nodiscard]] bool IsSet(const std::vector<std::uint8_t>& a_flags, const RE::NiPoint3& a_vHead, const RE::NiPoint3& a_origin) const noexcept
			{
				float fr = 0.0f;
				return a_flags.size() == cells.size() && FractionalRow(a_vHead, a_origin, fr) &&
				       a_flags[Index(static_cast<std::size_t>(fr + 0.5f), AzimuthToBin(a_vHead.x - a_origin.x, a_vHead.y - a_origin.y))] != 0;
			}

			// a_values, one per cell, where the push ray through a_vHead passes; 0 outside the grid.
			[[nodiscard]] float Interpolate(const std::vector<float>& a_values, const RE::NiPoint3& a_vHead, const RE::NiPoint3& a_origin) const noexcept
			{
				float fr = 0.0f;
				if (a_values.size() != cells.size() || !FractionalRow(a_vHead, a_origin, fr)) {
					return 0.0f;
				}
				float angle = std::atan2(a_vHead.y - a_origin.y, a_vHead.x - a_origin.x);
				if (angle < 0.0f) {
					angle += kTwoPi;
				}
				const float       fb = angle * (static_cast<float>(kBins) / kTwoPi) - 0.5f + static_cast<float>(kBins);  // bin centres sit at b + 0.5
				const auto        b = static_cast<std::size_t>(fb);
				const auto        r = static_cast<std::size_t>(fr);
				const float       wb = fb - static_cast<float>(b);
				const float       wr = fr - static_cast<float>(r);
				const std::size_t above = (std::min)(r + 1, rows - 1);
				return (1.0f - wr) * ((1.0f - wb) * a_values[Index(r, b % kBins)] + wb * a_values[Index(r, (b + 1) % kBins)]) +
				       wr * ((1.0f - wb) * a_values[Index(above, b % kBins)] + wb * a_values[Index(above, (b + 1) % kBins)]);
			}

			// When the push ray through a_vHead leaves through a closed ear opening, the distance along it to the
			// closing surface, interpolated between neighbouring samples so the surface has no steps. Callers ask only
			// after the ray itself missed the shell, so one closed sample among the four around the ray is enough: next
			// to a shell sample the ray can pass just beside the real edge, and that strip must be closed too, or its
			// unpushed vertices stretch the pushed hair around them into spikes.
			[[nodiscard]] bool LookupClosedOpening(const RE::NiPoint3& a_vHead, const RE::NiPoint3& a_origin, float& a_outT) const noexcept
			{
				if (closedCells == 0) {
					return false;
				}
				float fr = 0.0f;
				if (!FractionalRow(a_vHead, a_origin, fr)) {
					return false;
				}
				const float dx = a_vHead.x - a_origin.x;
				const float dy = a_vHead.y - a_origin.y;
				if (dx * dx + dy * dy < 1e-8f) {
					return false;
				}

				float angle = std::atan2(dy, dx);
				if (angle < 0.0f) {
					angle += kTwoPi;
				}
				const float        fb = angle * (static_cast<float>(kBins) / kTwoPi) - 0.5f;  // bin centres sit at b + 0.5
				const float        fbFloor = std::floor(fb);
				const float        wb = fb - fbFloor;
				const auto         binCount = static_cast<std::int64_t>(kBins);
				const auto         b0 = static_cast<std::size_t>(((static_cast<std::int64_t>(fbFloor) % binCount) + binCount) % binCount);
				const std::size_t  b1 = (b0 + 1) % kBins;
				const auto         r0 = static_cast<std::size_t>(fr);
				const std::size_t  r1 = (std::min)(r0 + 1, rows - 1);
				const float        wr = fr - static_cast<float>(r0);

				float      sumW = 0.0f;
				float      sumT = 0.0f;
				bool       anyClosed = false;
				float      closedT = 0.0f;
				const auto add = [&](std::size_t a_row, std::size_t a_bin, float a_w) {
					const std::size_t i = Index(a_row, a_bin);
					if (cells[i] == Cell::kClosedOpening) {
						anyClosed = true;
						closedT = t[i];
					}
					if (a_w > 0.0f && cells[i] != Cell::kOpen) {
						sumW += a_w;
						sumT += a_w * t[i];
					}
				};
				add(r0, b0, (1.0f - wr) * (1.0f - wb));
				add(r0, b1, (1.0f - wr) * wb);
				add(r1, b0, wr * (1.0f - wb));
				add(r1, b1, wr * wb);
				if (!anyClosed) {
					return false;
				}
				a_outT = sumW > 1e-4f ? sumT / sumW : closedT;
				return true;
			}
		};

		// a_sphereRows: rows to sample above the skull origin, or 0 for none (the rim profile alone needs none).
		HelmetCoverGrid SampleHelmetCoverGrid(
			const HelmetBVH&    a_helmetBVH,
			const RE::NiPoint3& a_origin,
			const AABB&         a_helmetAABB,
			std::size_t         a_sphereRows)
		{
			HelmetCoverGrid grid;
			if (a_helmetBVH.Empty() || !a_helmetAABB.IsValid()) {
				return grid;
			}
			if (a_helmetAABB.min.z < a_origin.z) {
				grid.cylinderRows = HelmetCoverGrid::kCylinderRows;
				grid.zMin = a_helmetAABB.min.z;
				grid.zStep = (a_origin.z - grid.zMin) / static_cast<float>(HelmetCoverGrid::kCylinderRows - 1);
			}
			grid.rows = a_sphereRows > 0 ? grid.SphereBaseRow() + a_sphereRows + 1 : grid.cylinderRows;
			grid.cells.assign(grid.rows * HelmetCoverGrid::kBins, HelmetCoverGrid::Cell::kOpen);
			grid.t.assign(grid.rows * HelmetCoverGrid::kBins, 0.0f);

			for (std::size_t r = 0; r < grid.rows; ++r) {
				for (std::size_t b = 0; b < HelmetCoverGrid::kBins; ++b) {
					RE::NiPoint3 rayOrig;
					RE::NiPoint3 dir;
					grid.CellRay(r, b, a_origin, rayOrig, dir);
					float hitT = 0.0f;
					if (a_helmetBVH.IntersectClosest(rayOrig, dir, kMinHitDist, 64.0f, hitT)) {
						grid.cells[grid.Index(r, b)] = HelmetCoverGrid::Cell::kShell;
						grid.t[grid.Index(r, b)] = hitT;
					}
				}
			}
			return grid;
		}

		constexpr std::size_t kMaxEarOpeningBins = 30;         // 60 degrees of azimuth
		constexpr float       kEarOpeningMargin = 0.1f;        // hair in a closed opening sits just under the closing surface
		constexpr float       kEarOpeningLateralCos = 0.64f;   // centre within ~50 degrees of straight left or right
		constexpr float       kEarOpeningHeadClearance = 0.5f;  // the closing surface stays this far outside the head

		// Closes, row by row, short runs of open cells between two shell cells, so hair in an ear slot is fitted
		// as if the helmet were there instead of sticking out through it. A run is closed only when it is:
		//  - at most kMaxEarOpeningBins wide, which leaves the face opening and the gap below a rim alone;
		//  - centred at the side of the head, which leaves eye slits and ponytail holes at the front and back alone;
		//  - under shell in every bin (helmet above it), which leaves gaps between spikes or hanging pieces alone;
		//  - closable outside the head: the surface, interpolated between the shell on both sides, clears the head.
		void CloseEarOpenings(HelmetCoverGrid& a_grid, const HelmetBVH& a_headBVH, const RE::NiPoint3& a_origin)
		{
			using Cell = HelmetCoverGrid::Cell;
			constexpr std::size_t kBins = HelmetCoverGrid::kBins;
			if (a_grid.rows == 0 || a_headBVH.Empty()) {
				return;
			}

			std::array<std::ptrdiff_t, kBins> topShellRow{};
			topShellRow.fill(-1);
			for (std::size_t r = 0; r < a_grid.rows; ++r) {
				for (std::size_t b = 0; b < kBins; ++b) {
					if (a_grid.cells[a_grid.Index(r, b)] == Cell::kShell) {
						topShellRow[b] = static_cast<std::ptrdiff_t>(r);
					}
				}
			}

			std::vector<float> fillT;
			for (std::size_t r = 0; r < a_grid.rows; ++r) {
				const auto isShell = [&](std::size_t a_bin) {
					return a_grid.cells[a_grid.Index(r, a_bin % kBins)] == Cell::kShell;
				};
				std::size_t start = 0;
				while (start < kBins && !isShell(start)) {
					++start;
				}
				if (start == kBins) {
					continue;  // no shell in this row
				}

				// Walk once around the row from a shell bin, so every run of open bins has shell on both sides.
				for (std::size_t k = 1; k < kBins;) {
					if (isShell(start + k)) {
						++k;
						continue;
					}
					std::size_t len = 0;
					while (k + len < kBins && !isShell(start + k + len)) {
						++len;
					}
					const std::size_t first = (start + k) % kBins;
					k += len;
					if (len > kMaxEarOpeningBins) {
						continue;
					}

					const float centre = (static_cast<float>(first) + 0.5f * static_cast<float>(len)) *
					                     (HelmetCoverGrid::kTwoPi / static_cast<float>(kBins));
					if (std::abs(std::cos(centre)) < kEarOpeningLateralCos) {
						continue;
					}

					const float tLeft = a_grid.t[a_grid.Index(r, (first + kBins - 1) % kBins)];
					const float tRight = a_grid.t[a_grid.Index(r, (first + len) % kBins)];
					fillT.assign(len, 0.0f);
					bool closable = true;
					for (std::size_t i = 0; i < len && closable; ++i) {
						const std::size_t b = (first + i) % kBins;
						if (topShellRow[b] <= static_cast<std::ptrdiff_t>(r)) {
							closable = false;
							break;
						}
						const float u = static_cast<float>(i + 1) / static_cast<float>(len + 1);
						fillT[i] = tLeft + (tRight - tLeft) * u;

						RE::NiPoint3 rayOrig;
						RE::NiPoint3 dir;
						a_grid.CellRay(r, b, a_origin, rayOrig, dir);
						float tHead = 0.0f;
						if (a_headBVH.IntersectFarthest(rayOrig, dir, kMinHitDist, 64.0f, tHead) &&
						    fillT[i] < tHead + kEarOpeningHeadClearance) {
							closable = false;
						}
					}
					if (!closable) {
						continue;
					}

					for (std::size_t i = 0; i < len; ++i) {
						const std::size_t idx = a_grid.Index(r, (first + i) % kBins);
						a_grid.cells[idx] = Cell::kClosedOpening;
						a_grid.t[idx] = fillT[i];
					}
					a_grid.closedCells += static_cast<std::uint32_t>(len);
					++a_grid.closedGaps;
				}
			}
		}

		// Per bin, the lowest row below the skull origin where the shell (or a closed ear opening) starts.
		AzimuthalRimProfile BuildAzimuthalRimProfile(const HelmetCoverGrid& a_grid)
		{
			AzimuthalRimProfile profile;
			for (std::size_t b = 0; b < AzimuthalRimProfile::kBins; ++b) {
				for (std::size_t r = 0; r < a_grid.cylinderRows; ++r) {
					const std::size_t idx = a_grid.Index(r, b);
					if (a_grid.cells[idx] != HelmetCoverGrid::Cell::kOpen) {
						profile.rimZ[b] = a_grid.zMin + static_cast<float>(r) * a_grid.zStep;
						profile.rimT[b] = a_grid.t[idx];
						profile.hasRim[b] = true;
						profile.valid = true;
						break;
					}
				}
			}

			if (!profile.valid) {
				return profile;
			}

			// 1 circular smoothing pass preserving sharp step-downs (>= 2.5 units)
			std::array<float, AzimuthalRimProfile::kBins> smoothZ = profile.rimZ;
			std::array<float, AzimuthalRimProfile::kBins> smoothT = profile.rimT;
			for (std::size_t b = 0; b < AzimuthalRimProfile::kBins; ++b) {
				if (!profile.hasRim[b]) {
					continue;
				}
				const std::size_t prev = (b + AzimuthalRimProfile::kBins - 1) % AzimuthalRimProfile::kBins;
				const std::size_t next = (b + 1) % AzimuthalRimProfile::kBins;
				float             sumZ = profile.rimZ[b] * 2.0f;
				float             sumT = profile.rimT[b] * 2.0f;
				float             weight = 2.0f;
				if (profile.hasRim[prev] && std::abs(profile.rimZ[b] - profile.rimZ[prev]) < 2.5f) {
					sumZ += profile.rimZ[prev];
					sumT += profile.rimT[prev];
					weight += 1.0f;
				}
				if (profile.hasRim[next] && std::abs(profile.rimZ[b] - profile.rimZ[next]) < 2.5f) {
					sumZ += profile.rimZ[next];
					sumT += profile.rimT[next];
					weight += 1.0f;
				}
				smoothZ[b] = sumZ / weight;
				smoothT[b] = sumT / weight;
			}
			profile.rimZ = smoothZ;
			profile.rimT = smoothT;

			return profile;
		}

		constexpr float kBrokenSideDifference = 0.4f;  // one side of the crown is this much more open than the other
		constexpr float kBrokenEdgeSlope = 0.8f;       // how fast hair rises back to its own height away from the edge
		constexpr float kBrokenEdgeLayer = 0.6f;       // pressed hair keeps its layers in order within this thickness
		constexpr float kBrokenEdgeHeadRoom = 0.35f;   // and is not pressed closer to the skin than this
		constexpr float kBrokenEdgeLap = 0.4f;         // hair may lie over the metal this close to the edge

		constexpr float kBreakHalfWidth = 3.0f;        // a break wanders this far from the middle of the head
		constexpr float kMinHoleArea = 1.0f;           // a damaged helmet has holes when this much metal is under the skin

		// Where the shell of a broken helmet ends: along the half it has lost (Weapon and Armor Destruction splits worn
		// helmets down the middle) and around its holes (CutSunkenMetal). The rim feather only eases hair below a rim, so
		// along this edge full-height hair would stand right next to hair pressed under the metal.
		struct BrokenShellEdge
		{
			struct Sample
			{
				RE::NiPoint3 pos;
				float        t{ 0.0f };  // distance along its ray, as in HelmetCoverGrid
			};
			std::vector<Sample> samples;  // empty for a whole helmet

			// How far along a ray that misses the shell hair may reach: level with the hair under the metal next to the
			// edge, and higher the farther the ray passes from it.
			[[nodiscard]] float Limit(const RE::NiPoint3& a_rayOrigin, const RE::NiPoint3& a_dir, float a_margin) const noexcept
			{
				float limit = (std::numeric_limits<float>::max)();
				for (const auto& s : samples) {
					const float away = (a_rayOrigin + a_dir * s.t - s.pos).Length();
					limit = (std::min)(limit, s.t - a_margin + kBrokenEdgeSlope * away);
				}
				return limit;
			}

			[[nodiscard]] float Distance(const RE::NiPoint3& a_p) const noexcept
			{
				float best = (std::numeric_limits<float>::max)();
				for (const auto& s : samples) {
					best = (std::min)(best, (s.pos - a_p).SqrLength());
				}
				return std::sqrt(best);
			}
		};

		constexpr float kUnderSkin = 0.08f;   // metal that clears the skin by no more than this counts as under it
		constexpr float kLiningRoom = 0.40f;  // hair needs this much room between the skin and the outer layer

		// Most helmets and hoods have a lining, which lies under the skin in places with the outer layer over it. That lining
		// is not what holds the hair in: hair kept under it would leave bare skin wherever one can see in between the layers.
		// For a push ray whose first metal is no farther out than the skin (a_skinT): true when it is such a lining, and where
		// the outer layer is. a_hood: metal right on the skin is then the mask one sees, not the outside of a lining.
		bool IsLiningUnderSkin(
			const HelmetBVH&    a_helmetBVH,
			const RE::NiPoint3& a_rayOrigin,
			const RE::NiPoint3& a_dir,
			float               a_skinT,
			bool                a_hood,
			float&              a_outOuterT) noexcept
		{
			return a_helmetBVH.IntersectClosest(a_rayOrigin, a_dir, a_skinT + (a_hood ? 0.0f : kUnderSkin), 64.0f, a_outOuterT) && a_outOuterT > a_skinT + kLiningRoom;
		}

		// True where the skin is the outermost surface: metal is only under it.
		bool IsSkinOutside(const HelmetBVH& a_helmetBVH, const RE::NiPoint3& a_rayOrigin, const RE::NiPoint3& a_dir, float a_skinT) noexcept
		{
			float over = 0.0f;
			return !a_helmetBVH.IntersectClosest(a_rayOrigin, a_dir, a_skinT, 64.0f, over);
		}

		// Presses everything past a_from into the space up to a_limit, keeping its order.
		float PressBelow(float a_dist, float a_from, float a_limit) noexcept
		{
			const float room = a_limit - a_from;
			return a_dist <= a_from ? a_dist : a_from + room * (1.0f - std::exp((a_from - a_dist) / room));
		}

		// True when the crown is covered on one side of the head and bare on the other, which no whole helmet is.
		bool HasLostOneSide(const HelmetBVH& a_helmetBVH, const RE::NiPoint3& a_origin)
		{
			std::array<float, 2> open{};
			std::array<float, 2> total{};
			for (float elev = 20.0f; elev < 90.0f; elev += 5.0f) {
				const float cosE = std::cos(elev * 0.01745329251994329577f);
				const float sinE = std::sin(elev * 0.01745329251994329577f);
				for (float azimuth = 4.0f; azimuth < 360.0f; azimuth += 8.0f) {
					const float        cosA = std::cos(azimuth * 0.01745329251994329577f);
					const float        sinA = std::sin(azimuth * 0.01745329251994329577f);
					const std::size_t  side = cosA < 0.0f ? 1 : 0;
					float              hitT = 0.0f;
					const RE::NiPoint3 dir(cosA * cosE, sinA * cosE, sinE);
					total[side] += cosE;
					open[side] += a_helmetBVH.IntersectClosest(a_origin, dir, kMinHitDist, 64.0f, hitT) ? 0.0f : cosE;
				}
			}
			return std::abs(open[0] / total[0] - open[1] / total[1]) > kBrokenSideDifference;
		}

		// A helmet without the metal that lies under the skin (CutSunkenMetal).
		struct CutShell
		{
			HelmetBVH bvh;
			float     holeArea{ 0.0f };  // how much of the outer shell was cut away with nothing left over it
		};

		constexpr float kCutPieceSize = 0.5f;     // triangles crossing the skin are cut into pieces this small
		constexpr float kOuterMetalReach = 3.0f;  // metal this close outside a point covers it; farther out is an ornament

		// Weapon and Armor Destruction seldom cuts holes in a helmet: it dents the metal until it is under the skin, and the
		// skin in front of it is what makes it look broken. So metal under the skin is a hole, like the half a split helmet
		// has lost: hair is not fitted under it. Cuts away the linings inside the head as well. A whole helmet hides hair
		// pushed down to them, but next to a hole that leaves bare scalp.
		CutShell CutSunkenMetal(const HelmetBVH& a_helmetBVH, const HelmetBVH& a_headBVH, const RE::NiPoint3& a_origin)
		{
			struct Corner
			{
				RE::NiPoint3 pos;
				float        depth{ 0.0f };  // under the skin; negative outside the head
			};
			const auto rayTo = [&](const RE::NiPoint3& a_p, RE::NiPoint3& a_outOrigin, RE::NiPoint3& a_outDir) {
				a_outOrigin = RE::NiPoint3(a_origin.x, a_origin.y, (std::min)(a_origin.z, a_p.z));
				const RE::NiPoint3 vec = a_p - a_outOrigin;
				const float        dist = vec.Length();
				a_outDir = vec / (std::max)(dist, kMinRayDist);
				return dist;
			};
			const auto cornerAt = [&](const RE::NiPoint3& a_p) {
				RE::NiPoint3 rayOrigin;
				RE::NiPoint3 dir;
				const float  dist = rayTo(a_p, rayOrigin, dir);
				float        skin = 0.0f;
				if (dist < kMinRayDist) {
					return Corner{ a_p, kMinRayDist };
				}
				return Corner{ a_p, a_headBVH.IntersectFarthest(rayOrigin, dir, kMinHitDist, 64.0f, skin) ? skin - dist : -dist };
			};
			// Neighbouring triangles share their corners, and a dented helmet has thousands.
			std::unordered_map<std::uint64_t, float> depths;
			const auto                               sharedCornerAt = [&](const RE::NiPoint3& a_p) {
                const auto [it, isNew] = depths.try_emplace(FitHasher().Value(a_p).Finish(), 0.0f);
                if (isNew) {
                    it->second = cornerAt(a_p).depth;
                }
                return Corner{ a_p, it->second };
			};
			// Counts a piece cut away from the outer side of the shell, unless other metal still covers the skin there.
			const auto holeAreaOf = [&](const Corner& a_a, const Corner& a_b, const Corner& a_c) {
				const RE::NiPoint3 normal = (a_b.pos - a_a.pos).Cross(a_c.pos - a_a.pos);
				RE::NiPoint3       rayOrigin;
				RE::NiPoint3       dir;
				const float        dist = rayTo((a_a.pos + a_b.pos + a_c.pos) / 3.0f, rayOrigin, dir);
				const float        skin = dist + (a_a.depth + a_b.depth + a_c.depth) / 3.0f;
				float              hitT = 0.0f;
				if (normal.Dot(dir) <= 0.0f || a_helmetBVH.IntersectClosest(rayOrigin, dir, (std::max)(skin, kMinHitDist), skin + kOuterMetalReach, hitT)) {
					return 0.0f;
				}
				return 0.5f * normal.Length();
			};

			struct Piece
			{
				Corner a, b, c;
			};
			CutShell              out;
			std::vector<Triangle> tris;
			std::vector<Piece>    pending;
			std::vector<Piece>    kept;
			tris.reserve(a_helmetBVH.Triangles().size());
			for (const auto& tri : a_helmetBVH.Triangles()) {
				bool cut = false;
				kept.clear();
				pending.push_back({ sharedCornerAt(tri.v0), sharedCornerAt(tri.v1), sharedCornerAt(tri.v2) });
				while (!pending.empty()) {
					Piece p = pending.back();
					pending.pop_back();
					const float ab = (p.b.pos - p.a.pos).Length();
					const float bc = (p.c.pos - p.b.pos).Length();
					const float ca = (p.a.pos - p.c.pos).Length();
					const float size = (std::max)({ ab, bc, ca });
					const float shallowest = (std::min)({ p.a.depth, p.b.depth, p.c.depth });
					const float deepest = (std::max)({ p.a.depth, p.b.depth, p.c.depth });
					// A piece that is farther from the skin than it is wide does not cross it.
					if (size > kCutPieceSize && shallowest < 0.5f * size && deepest > -0.5f * size) {
						if (bc >= ab && bc >= ca) {
							p = { p.b, p.c, p.a };
						} else if (ca > ab) {
							p = { p.c, p.a, p.b };
						}
						const Corner mid = cornerAt((p.a.pos + p.b.pos) * 0.5f);
						pending.push_back({ p.a, mid, p.c });
						pending.push_back({ mid, p.b, p.c });
					} else if (p.a.depth + p.b.depth + p.c.depth > 0.0f) {
						cut = true;
						out.holeArea += holeAreaOf(p.a, p.b, p.c);
					} else {
						kept.push_back(p);
					}
				}
				if (!cut) {
					tris.push_back(tri);
					continue;
				}
				for (const auto& p : kept) {
					Triangle t;
					t.v0 = p.a.pos;
					t.v1 = p.b.pos;
					t.v2 = p.c.pos;
					t.centroid = (t.v0 + t.v1 + t.v2) / 3.0f;
					t.bounds.Expand(t.v0);
					t.bounds.Expand(t.v1);
					t.bounds.Expand(t.v2);
					tris.push_back(t);
				}
			}
			out.bvh.Build(std::move(tris));
			return out;
		}

		// a_helmetBVH is the helmet after CutSunkenMetal, a_wholeBVH before it.
		BrokenShellEdge FindBrokenShellEdge(
			const HelmetBVH&    a_helmetBVH,
			const HelmetBVH&    a_wholeBVH,
			const RE::NiPoint3& a_origin,
			const AABB&         a_helmetAABB,
			bool                a_lostOneSide)
		{
			using Cell = HelmetCoverGrid::Cell;
			constexpr std::size_t kBins = HelmetCoverGrid::kBins;

			BrokenShellEdge edge;
			const auto      grid = SampleHelmetCoverGrid(a_helmetBVH, a_origin, a_helmetAABB, HelmetCoverGrid::kCrownRows);
			const auto      whole = SampleHelmetCoverGrid(a_wholeBVH, a_origin, a_helmetAABB, HelmetCoverGrid::kCrownRows);

			// The opening the lost half left: open cells connected to the bare part of the crown. Eye slots and other holes
			// in the half that is still there are not part of it.
			constexpr std::size_t    kFirstCrownRow = 8;  // 20 degrees
			std::vector<bool>        lost(grid.cells.size(), false);
			std::vector<std::size_t> pending;
			const auto               visit = [&](std::size_t a_cell) {
                if (grid.cells[a_cell] == Cell::kOpen && !lost[a_cell]) {
                    lost[a_cell] = true;
                    pending.push_back(a_cell);
                }
			};
			if (a_lostOneSide) {
				for (std::size_t i = grid.Index(grid.SphereBaseRow() + kFirstCrownRow, 0); i < grid.cells.size(); ++i) {
					visit(i);
				}
			}
			while (!pending.empty()) {
				const std::size_t cell = pending.back();
				const std::size_t row = cell / kBins;
				const std::size_t bin = cell % kBins;
				pending.pop_back();
				visit(grid.Index(row, (bin + 1) % kBins));
				visit(grid.Index(row, (bin + kBins - 1) % kBins));
				if (row > 0) {
					visit(cell - kBins);
				}
				if (row + 1 < grid.rows) {
					visit(cell + kBins);
				}
			}

			const auto isSunken = [&](std::size_t a_cell) {
				return grid.cells[a_cell] == Cell::kOpen && whole.cells[a_cell] != Cell::kOpen;
			};
			for (std::size_t r = 0; r < grid.rows; ++r) {
				for (std::size_t b = 0; b < kBins; ++b) {
					const std::size_t cell = grid.Index(r, b);
					if (grid.cells[cell] == Cell::kOpen) {
						continue;
					}
					const std::size_t next = grid.Index(r, (b + 1) % kBins);
					const std::size_t previous = grid.Index(r, (b + kBins - 1) % kBins);
					const bool        hasAbove = r + 1 < grid.rows;
					RE::NiPoint3      rayOrig;
					RE::NiPoint3      dir;
					grid.CellRay(r, b, a_origin, rayOrig, dir);
					const float        t = grid.t[cell];
					const RE::NiPoint3 pos = rayOrig + dir * t;
					const bool atHole = isSunken(next) || isSunken(previous) || (hasAbove && isSunken(cell + kBins)) || (r > 0 && isSunken(cell - kBins));
					// Shell with nothing below it only is an ordinary rim, which the rim feather handles, and farther from
					// the middle it is the edge of the face opening, as on a whole helmet.
					const bool atBreak = std::abs(pos.x) < kBreakHalfWidth && (lost[next] || lost[previous] || (hasAbove && lost[cell + kBins]));
					if (atHole || atBreak) {
						edge.samples.push_back({ pos, t });
					}
				}
			}
			return edge;
		}

		constexpr float       kOpeningRise = 0.25f;          // hair in an opening rises by this times the square of the distance to the edge
		constexpr float       kOpeningMetalGap = 0.08f;      // it stays this far inside the metal's surface ...
		constexpr float       kOpeningFaceGap = 0.15f;       // ... but at least this far over the face, where that is as far out
		constexpr float       kOrnamentGap = 1.5f;           // metal this much farther out than the wall around it is an ornament
		constexpr std::size_t kOrnamentWallReach = 4;        // cells around one that tell how far out the wall is
		constexpr std::size_t kOrnamentReach = 6;            // cells an opening goes on behind an ornament
		constexpr float       kFaceBridge = 3.5f;            // hair spans hollows of the face up to this high: the eye sockets ...
		constexpr float       kEyeBulge = 0.3f;              // ... whose eyes, not part of the head mesh, stand out up to this much

		// Where hair leaves the metal at an opening of a helmet: the face opening, eye holes, the edge of a cap over the brow
		// and temples, or the gap between two strips at the back. Hair under the metal is pressed in, so hair of its own height
		// right beside it would come out in a block. Along this edge it is level with the hair under the metal, and it rises
		// away from it, slowly at first, lying over the face. The lower rim is left to the rim feather, and ear openings to
		// CloseEarOpenings.
		struct OpeningEdge
		{
			std::vector<BrokenShellEdge::Sample> samples;
			float                                nearest{ 0.0f };  // the smallest t of the samples
			std::vector<float>                   faceT;            // per cell of the cover grid, how far out the face is
			std::vector<std::uint8_t>            enclosed;         // per cell, 1 in an eye hole or the like; empty without any

			// How far along the push ray through a_vHead hair at a_dist may stay.
			[[nodiscard]] float Ease(
				const HelmetCoverGrid& a_grid,
				const RE::NiPoint3&    a_vHead,
				const RE::NiPoint3&    a_origin,
				const RE::NiPoint3&    a_rayOrigin,
				const RE::NiPoint3&    a_dir,
				float                  a_dist,
				float                  a_margin) const noexcept
			{
				if (samples.empty() || a_dist <= nearest - a_margin - kBrokenEdgeLayer) {
					return a_dist;
				}
				float metal = (std::numeric_limits<float>::max)();  // the metal's surface, continued into the opening
				for (const auto& s : samples) {
					metal = (std::min)(metal, s.t + kOpeningRise * (a_rayOrigin + a_dir * s.t - s.pos).SqrLength());
				}
				if (a_dist <= metal - a_margin - kBrokenEdgeLayer) {
					return a_dist;
				}
				const float face = (std::max)(a_grid.Interpolate(faceT, a_vHead, a_origin), kMinRadius);
				const float inside = (std::min)((std::max)(metal - a_margin, face + kOpeningFaceGap + kBrokenEdgeHeadRoom), metal - kOpeningMetalGap);
				const float limit = (std::max)(inside, face + kOpeningFaceGap);
				const float from = (std::max)(limit - kBrokenEdgeLayer, face + 0.3f * kOpeningFaceGap);
				return PressBelow(a_dist, from, limit);
			}
		};

		// a_grid: the cover grid the hair is fitted with, sampled with the sphere rows, after CloseEarOpenings. a_whole: the
		// same for the helmet as it is worn. They differ for a broken helmet, whose holes FindBrokenShellEdge handles.
		OpeningEdge FindOpeningEdge(
			const HelmetCoverGrid& a_grid,
			const HelmetCoverGrid& a_whole,
			const HelmetBVH&       a_headBVH,
			const RE::NiPoint3&    a_origin,
			bool                   a_lostOneSide)
		{
			using Cell = HelmetCoverGrid::Cell;
			constexpr std::size_t kBins = HelmetCoverGrid::kBins;

			OpeningEdge edge;
			if (a_grid.rows <= a_grid.cylinderRows || a_whole.cells.size() != a_grid.cells.size()) {
				return edge;
			}
			const std::size_t cellCount = a_grid.cells.size();
			const auto        forNeighbours = [&](std::size_t a_cell, auto&& a_fn) {
				const std::size_t r = a_cell / kBins;
				const std::size_t b = a_cell % kBins;
				a_fn(a_grid.Index(r, (b + 1) % kBins));
				a_fn(a_grid.Index(r, (b + kBins - 1) % kBins));
				if (r > 0) {
					a_fn(a_cell - kBins);
				}
				if (r + 1 < a_grid.rows) {
					a_fn(a_cell + kBins);
				}
			};

			std::vector<std::uint8_t> open(cellCount, 0);
			std::vector<std::size_t>  reached;
			for (std::size_t i = 0; i < cellCount; ++i) {
				if (a_whole.cells[i] == Cell::kOpen && a_grid.cells[i] != Cell::kClosedOpening) {
					open[i] = 1;
					reached.push_back(i);
				}
			}
			// An opening goes on behind a horn or another ornament beside it: that metal does not hold the hair in.
			const auto isOrnament = [&](std::size_t a_cell) {
				const std::size_t r = a_cell / kBins;
				const std::size_t b = a_cell % kBins;
				float             wall = 64.0f;
				for (std::size_t i = r - (std::min)(r, kOrnamentWallReach); i <= (std::min)(r + kOrnamentWallReach, a_grid.rows - 1); ++i) {
					for (std::size_t j = 0; j <= 2 * kOrnamentWallReach; ++j) {
						const std::size_t nearby = a_grid.Index(i, (b + kBins - kOrnamentWallReach + j) % kBins);
						if (a_whole.cells[nearby] == Cell::kShell) {
							wall = (std::min)(wall, a_whole.t[nearby]);
						}
					}
				}
				return a_whole.t[a_cell] > wall + kOrnamentGap;
			};
			for (std::size_t step = 0, i = 0; step < kOrnamentReach; ++step) {
				for (const std::size_t end = reached.size(); i < end; ++i) {
					forNeighbours(reached[i], [&](std::size_t a_next) {
						if (!open[a_next] && a_whole.cells[a_next] == Cell::kShell && a_grid.cells[a_next] != Cell::kClosedOpening && isOrnament(a_next)) {
							open[a_next] = 1;
							reached.push_back(a_next);
						}
					});
				}
			}

			for (std::size_t cell = 0; cell < cellCount; ++cell) {
				if (open[cell] || a_grid.cells[cell] != Cell::kShell) {
					continue;
				}
				const std::size_t r = cell / kBins;
				const std::size_t b = cell % kBins;
				RE::NiPoint3      rayOrig;
				RE::NiPoint3      dir;
				a_grid.CellRay(r, b, a_origin, rayOrig, dir);
				const bool aboveOrigin = r > a_grid.SphereBaseRow();
				const RE::NiPoint3 pos = rayOrig + dir * a_grid.t[cell];
				float              skinT = 0.0f;
				if (!a_headBVH.Empty() && a_headBVH.IntersectFarthest(rayOrig, dir, kMinHitDist, 64.0f, skinT) && a_grid.t[cell] < skinT) {
					continue;  // under the skin, such as the cloth of a hood inside the neck: it holds no hair in
				}
				if (a_lostOneSide && std::abs(pos.x) < kBreakHalfWidth) {
					continue;  // the break itself
				}
				const bool atSide = open[a_grid.Index(r, (b + 1) % kBins)] || open[a_grid.Index(r, (b + kBins - 1) % kBins)];
				const bool overOpening = aboveOrigin && open[cell - kBins];
				const bool underOpening = r + 1 < a_grid.rows && open[cell + kBins];
				if (atSide || overOpening || underOpening) {
					edge.nearest = edge.samples.empty() ? a_grid.t[cell] : (std::min)(edge.nearest, a_grid.t[cell]);
					edge.samples.push_back({ pos, a_grid.t[cell] });
				}
			}
			if (edge.samples.empty()) {
				return edge;
			}

			// Openings with metal all around, such as eye holes.
			std::vector<std::uint8_t> seen(cellCount, 0);
			for (std::size_t start = 0; start < cellCount; ++start) {
				if (seen[start] || !open[start]) {
					continue;
				}
				seen[start] = 1;
				reached.assign(1, start);
				bool enclosed = true;
				for (std::size_t i = 0; i < reached.size(); ++i) {
					enclosed = enclosed && reached[i] >= kBins && reached[i] + kBins < cellCount;
					forNeighbours(reached[i], [&](std::size_t a_next) {
						if (!seen[a_next] && open[a_next]) {
							seen[a_next] = 1;
							reached.push_back(a_next);
						}
					});
				}
				if (enclosed) {
					edge.enclosed.resize(cellCount, 0);
					for (const std::size_t cell : reached) {
						edge.enclosed[cell] = 1;
					}
				}
			}

			// The face as hair lies over it: from brow to cheek, not into the eye sockets.
			edge.faceT.assign(cellCount, 0.0f);
			std::vector<float> rho(a_grid.rows);
			std::vector<float> z(a_grid.rows);
			for (std::size_t b = 0; b < kBins; ++b) {
				RE::NiPoint3 rayOrig;
				RE::NiPoint3 dir;
				for (std::size_t r = 0; r < a_grid.rows; ++r) {
					a_grid.CellRay(r, b, a_origin, rayOrig, dir);
					float tHead = 0.0f;
					if (!a_headBVH.Empty() && a_headBVH.IntersectFarthest(rayOrig, dir, kMinHitDist, 64.0f, tHead)) {
						edge.faceT[a_grid.Index(r, b)] = tHead;
					}
					rho[r] = tHead * std::sqrt(dir.x * dir.x + dir.y * dir.y);
					z[r] = rayOrig.z + tHead * dir.z;
				}
				for (std::size_t r = 0; r < a_grid.rows; ++r) {
					a_grid.CellRay(r, b, a_origin, rayOrig, dir);
					const float across = std::sqrt(dir.x * dir.x + dir.y * dir.y);
					float&      face = edge.faceT[a_grid.Index(r, b)];
					const float skin = face;
					for (std::size_t low = r; low-- > 0;) {
						if (rho[low] <= 0.0f) {
							continue;
						}
						if (z[r] - z[low] > kFaceBridge) {
							break;
						}
						for (std::size_t high = r + 1; high < a_grid.rows && z[high] - z[low] <= kFaceBridge; ++high) {
							if (rho[high] <= 0.0f || z[high] <= z[low]) {
								continue;
							}
							const float dz = z[high] - z[low];
							const float dRho = rho[high] - rho[low];
							const float facing = across * dz - dir.z * dRho;
							if (facing > 1e-3f) {
								face = (std::max)(face, (rho[low] * dz - (z[low] - rayOrig.z) * dRho) / facing);
							}
						}
					}
					face += (std::min)(0.6f * (face - skin), kEyeBulge);
				}
			}
			return edge;
		}

		struct VertexPushResult
		{
			RE::NiPoint3 newHeadPos;
			float        pushDist{ 0.0f };
			bool         pushed{ false };
			bool         feathered{ false };
			bool         skullClamped{ false };
			bool         earOpening{ false };  // pushed under the surface closing an ear opening
			bool         circlet{ false };     // moved by the circlet fit (ApplyCircletFit)
		};

		// a_closedOpenings: when set, hair whose push ray leaves through a closed ear opening is pushed under the
		// surface closing it, as if the helmet shell were there.
		VertexPushResult EvaluateVertexPush(
			const RE::NiPoint3&        a_vHead,
			const RE::NiPoint3&        a_origin,
			const HelmetBVH&           a_helmetBVH,
			const HelmetBVH&           a_headBVH,
			const AzimuthalRimProfile& a_rimProfile,
			const BrokenShellEdge&     a_brokenEdge,
			const HelmetCoverGrid*     a_closedOpenings,
			const HelmetCoverGrid&     a_grid,
			const OpeningEdge&         a_openingEdge,
			float                      a_activeMargin,
			float                      a_rimFeatherHeight,
			float                      a_rimSlopeFactor)
		{
			VertexPushResult res;

			// Continuous capsule-axis ray origin: spherical above O.z, horizontal cylindrical below O.z
			const RE::NiPoint3 rayOrigin(a_origin.x, a_origin.y, (std::min)(a_origin.z, a_vHead.z));
			const RE::NiPoint3 vec = a_vHead - rayOrigin;
			const float        distV = vec.Length();
			if (distV < kMinRayDist) {
				return res;
			}

			const RE::NiPoint3 dir = vec / distV;
			float              hitT = 0.0f;
			bool               hitHelmet = a_helmetBVH.IntersectClosest(rayOrigin, dir, kMinHitDist, distV + a_activeMargin, hitT);
			bool               hitOpening = false;
			float              margin = a_activeMargin;
			if (!hitHelmet && a_closedOpenings) {
				// No shell to clear in an opening: hair sits level with it, which also keeps it off the ear (the
				// opening is only closed where its surface clears the head by kEarOpeningHeadClearance).
				float openingT = 0.0f;
				if (a_closedOpenings->LookupClosedOpening(a_vHead, a_origin, openingT) && openingT < distV + kEarOpeningMargin) {
					hitT = openingT;
					hitHelmet = true;
					hitOpening = true;
					margin = kEarOpeningMargin;
				}
			}
			if (hitHelmet) {
				if (distV > hitT - margin) {
					float targetDist = std::clamp(hitT - margin, kMinRadius, distV);

					float      tHeadMax = 0.0f;
					const bool hasHeadHit = !a_headBVH.Empty() &&
					                        a_headBVH.IntersectFarthest(rayOrigin, dir, kMinHitDist, 64.0f, tHeadMax);
					if (hasHeadHit && distV >= tHeadMax && hitT > tHeadMax + kUnderSkin) {
						const float safeFloor = (std::min)(tHeadMax + 0.05f, hitT - 0.08f);
						const float clampedFloor = (std::min)(safeFloor, distV);
						if (targetDist < clampedFloor) {
							targetDist = clampedFloor;
							res.skullClamped = true;
						}
					} else if (float outerT = 0.0f; hasHeadHit && distV >= tHeadMax && !hitOpening && hitT <= tHeadMax + kUnderSkin &&
					           (IsLiningUnderSkin(a_helmetBVH, rayOrigin, dir, tHeadMax, a_rimProfile.hood, outerT) ||
					               (a_rimProfile.hood && a_vHead.z < a_origin.z && IsSkinOutside(a_helmetBVH, rayOrigin, dir, tHeadMax)))) {
						// Hair lies on the skin here, under the outer layer. In the face opening of a hood it also does where a mask
						// sinks into the cheeks with nothing over it; higher up, or on a helmet, that would put hair outside.
						const float room = outerT > tHeadMax ? 0.5f * (outerT - tHeadMax) : 64.0f;
						const float over = PressBelow(distV, tHeadMax + 0.05f, tHeadMax + (std::min)(room, 0.05f + kBrokenEdgeHeadRoom));
						if (over > targetDist) {
							targetDist = (std::min)(over, distV);
							res.skullClamped = true;
						}
					} else if (hasHeadHit && distV >= tHeadMax && !hitOpening && !a_brokenEdge.samples.empty()) {
						// The metal is dented into the head here. Next to the broken edge, hair following it down would leave
						// a strip of bare skin, so it stays over the skin at the edge and goes under the metal from there.
						const float away = a_brokenEdge.Distance(rayOrigin + dir * hitT) / kBrokenEdgeLap;
						if (away < 1.0f) {
							const float over = PressBelow(distV, tHeadMax + 0.05f, tHeadMax + 0.05f + kBrokenEdgeHeadRoom);
							targetDist += (1.0f - away * away) * ((std::max)(over, targetDist) - targetDist);
						}
					}

					if (!hitOpening) {
						// Beside an opening the metal hit can be a horn far outside it.
						const float eased = a_openingEdge.Ease(a_grid, a_vHead, a_origin, rayOrigin, dir, distV, a_activeMargin);
						if (eased < targetDist - 0.5f * kOrnamentGap) {
							targetDist = eased;
						}
					}

					const float pushDist = distV - targetDist;
					if (pushDist > 1e-4f) {
						res.newHeadPos = rayOrigin + dir * targetDist;
						res.pushDist = pushDist;
						res.pushed = true;
						res.earOpening = hitOpening;
					}
				}
				return res;
			}

			// Azimuthal rim profile + slope-limited feathering below helmet rim (Open Helmet mode only)
			if (a_rimProfile.valid && a_vHead.z < a_origin.z) {
				const std::size_t bin = AzimuthToBin(a_vHead.x - a_origin.x, a_vHead.y - a_origin.y);
				if (a_rimProfile.hasRim[bin] && a_vHead.z < a_rimProfile.rimZ[bin]) {
					const float dz = a_rimProfile.rimZ[bin] - a_vHead.z;
					const float rimT = a_rimProfile.rimT[bin];

					float      tHeadMax = 0.0f;
					const bool hasHeadHit = !a_headBVH.Empty() &&
					                        a_headBVH.IntersectFarthest(rayOrigin, dir, kMinHitDist, 64.0f, tHeadMax);

					float targetAtRim = std::clamp(rimT - a_activeMargin, kMinRadius, distV);
					if (hasHeadHit && distV >= tHeadMax) {
						if (rimT > tHeadMax + 0.08f) {
							const float rimFloor = (std::min)(tHeadMax + 0.05f, rimT - 0.08f);
							targetAtRim = (std::min)((std::max)(targetAtRim, rimFloor), distV);
						}
						targetAtRim = (std::min)((std::max)(targetAtRim, tHeadMax + 0.05f), distV);
					}

					const float pushAtRim = distV - targetAtRim;
					if (pushAtRim > 0.0f) {
						const float featherH = std::clamp(
							(std::max)(a_rimFeatherHeight, pushAtRim * a_rimSlopeFactor),
							a_rimFeatherHeight,
							24.0f);
						if (featherH > 1e-4f && dz < featherH) {
							const float u = dz / featherH;
							const float alpha = 1.0f - (3.0f * u * u - 2.0f * u * u * u);
							float       newDist = distV - alpha * pushAtRim;
							if (hasHeadHit && distV >= tHeadMax) {
								const float neckFloor = (std::min)(tHeadMax + 0.05f, distV);
								if (newDist < neckFloor) {
									newDist = neckFloor;
									res.skullClamped = true;
								}
							}
							const float pushDist = distV - newDist;
							if (pushDist > 1e-4f) {
								res.newHeadPos = rayOrigin + dir * newDist;
								res.pushDist = pushDist;
								res.pushed = true;
								res.feathered = true;
							}
						}
					}
				}
			}

			// In an opening, wherever the rim feather has not already pressed the hair lower.
			const float eased = a_openingEdge.Ease(a_grid, a_vHead, a_origin, rayOrigin, dir, distV, a_activeMargin);
			if (const float pushDist = distV - eased; pushDist > 1e-4f && pushDist > res.pushDist) {
				res.newHeadPos = rayOrigin + dir * eased;
				res.pushDist = pushDist;
				res.pushed = true;
				res.feathered = true;
			}

			// The same beside the edge of a broken helmet.
			if (!a_brokenEdge.samples.empty()) {
				float      tHeadMax = 0.0f;
				const bool overHead = !a_headBVH.Empty() &&
				                      a_headBVH.IntersectFarthest(rayOrigin, dir, kMinHitDist, 64.0f, tHeadMax) && distV >= tHeadMax;
				const float floor = overHead ? tHeadMax + 0.05f : kMinRadius;
				const float limit = (std::max)(a_brokenEdge.Limit(rayOrigin, dir, a_activeMargin), floor + kBrokenEdgeHeadRoom);
				const float from = (std::max)(limit - kBrokenEdgeLayer, floor);
				const float newDist = PressBelow(distV, from, limit);
				const float pushDist = distV - newDist;
				if (pushDist > 1e-4f && pushDist > res.pushDist) {
					res.newHeadPos = rayOrigin + dir * newDist;
					res.pushDist = pushDist;
					res.pushed = true;
					res.feathered = true;
				}
			}

			return res;
		}

		// A circlet is a thin band around the cranium, not a shell over it, so it is fitted from a 2D spherical
		// (azimuth, elevation) profile centered on the cranium instead of per-vertex ray hits or horizontal rings:
		// per azimuth bin and elevation row, the inner and outer spherical radii from the cranium center. Hair
		// within the band's elevation is moved in to its inner radius (iCircletMode 1: the circlet covers the hair)
		// or out past its outer radius (iCircletMode 2: the hair covers the circlet), and eases back above and below
		// the band over fCircletFeatherHeight along the skull's curvature.
		struct CircletProfile
		{
			static constexpr std::size_t kBins = AzimuthalRimProfile::kBins;
			static constexpr float       kTwoPi = 6.28318530717958647692f;

			struct Sample
			{
				float alpha{ 0.0f };
				float innerT{ 0.0f };
				float outerT{ 0.0f };
				float edgeHeadT{ 0.0f };
				bool  hasEdgeHeadT{ false };
				bool  inBand{ false };
			};

			RE::NiPoint3             origin{};
			float                    minElev{ 0.0f };
			float                    maxElev{ 0.0f };
			float                    elevStep{ 0.0f };
			std::size_t              rows{ 0 };
			std::vector<float>       cellInnerT;
			std::vector<float>       cellOuterT;

			std::array<float, kBins>       lowElev{};
			std::array<float, kBins>       highElev{};
			std::array<float, kBins>       lowInnerT{};
			std::array<float, kBins>       lowOuterT{};
			std::array<float, kBins>       lowHeadT{};
			std::array<float, kBins>       highInnerT{};
			std::array<float, kBins>       highOuterT{};
			std::array<float, kBins>       highHeadT{};
			std::array<bool, kBins>        hasLowHead{};
			std::array<bool, kBins>        hasHighHead{};
			std::array<float, kBins>       weight{};     // 1 where the band is, easing to 0 past the ends of an open circlet
			std::array<bool, kBins>        hasBand{};    // the band itself crosses this bin
			std::array<bool, kBins>        hasValues{};  // hasBand, or close enough to an end of the band to ease out
			std::array<std::size_t, kBins> srcBin{};     // band bin supplying cell data (own index when hasBand)
			float                          featherHeight{ 0.0f };
			bool                           hairOverCirclet{ false };
			bool                           valid{ false };
			std::uint32_t                  bandBins{ 0 };

			[[nodiscard]] std::size_t CellIndex(std::size_t a_bin, std::size_t a_row) const noexcept
			{
				return a_bin * rows + a_row;
			}

			void SampleBinAtElev(std::size_t a_bin, float a_elev, float& a_outIn, float& a_outOut) const noexcept
			{
				const std::size_t src = srcBin[a_bin];
				if (rows == 0 || elevStep <= 1e-6f) {
					a_outIn = lowInnerT[src];
					a_outOut = lowOuterT[src];
					return;
				}
				const float       e = std::clamp(a_elev, lowElev[src], highElev[src]);
				const float       fr = (e - minElev) / elevStep;
				const std::size_t r0 = std::clamp<std::size_t>(static_cast<std::size_t>(std::floor(fr)), 0, rows - 1);
				const std::size_t r1 = (std::min)(r0 + 1, rows - 1);
				const float       wr = std::clamp(fr - static_cast<float>(r0), 0.0f, 1.0f);

				const std::size_t idx0 = CellIndex(src, r0);
				const std::size_t idx1 = CellIndex(src, r1);
				const bool        v0 = cellInnerT[idx0] >= 0.0f;
				const bool        v1 = cellInnerT[idx1] >= 0.0f;
				if (v0 && v1) {
					a_outIn = (1.0f - wr) * cellInnerT[idx0] + wr * cellInnerT[idx1];
					a_outOut = (1.0f - wr) * cellOuterT[idx0] + wr * cellOuterT[idx1];
				} else if (v0) {
					a_outIn = cellInnerT[idx0];
					a_outOut = cellOuterT[idx0];
				} else if (v1) {
					a_outIn = cellInnerT[idx1];
					a_outOut = cellOuterT[idx1];
				} else {
					const float span = (std::max)(highElev[src] - lowElev[src], 1e-4f);
					const float t = std::clamp((e - lowElev[src]) / span, 0.0f, 1.0f);
					a_outIn = (1.0f - t) * lowInnerT[src] + t * highInnerT[src];
					a_outOut = (1.0f - t) * lowOuterT[src] + t * highOuterT[src];
				}
			}

			[[nodiscard]] bool LookupBins(
				const RE::NiPoint3& a_p,
				std::size_t&        a_b0,
				std::size_t&        a_b1,
				float&              a_w0,
				float&              a_w1,
				float&              a_bandWeight,
				float&              a_lowE,
				float&              a_highE,
				float&              a_elev) const noexcept
			{
				const float dx = a_p.x - origin.x;
				const float dy = a_p.y - origin.y;
				const float dz = a_p.z - origin.z;
				const float horiz = std::sqrt(dx * dx + dy * dy);
				if (horiz < 0.25f) {
					return false;
				}
				float angle = std::atan2(dy, dx);
				if (angle < 0.0f) {
					angle += kTwoPi;
				}
				const float       fb = angle * (static_cast<float>(kBins) / kTwoPi) - 0.5f;  // bin centres sit at b + 0.5
				const float       fbFloor = std::floor(fb);
				const float       wb = fb - fbFloor;
				const auto        binCount = static_cast<std::int64_t>(kBins);
				const auto        b0 = static_cast<std::size_t>(((static_cast<std::int64_t>(fbFloor) % binCount) + binCount) % binCount);
				const std::size_t b1 = (b0 + 1) % kBins;

				float       w0 = hasValues[b0] ? 1.0f - wb : 0.0f;
				float       w1 = hasValues[b1] ? wb : 0.0f;
				const float sum = w0 + w1;
				if (sum <= 1e-6f) {
					return false;
				}
				a_bandWeight = w0 * weight[b0] + w1 * weight[b1];
				w0 /= sum;
				w1 /= sum;
				a_b0 = b0;
				a_b1 = b1;
				a_w0 = w0;
				a_w1 = w1;
				a_lowE = w0 * lowElev[b0] + w1 * lowElev[b1];
				a_highE = w0 * highElev[b0] + w1 * highElev[b1];
				a_elev = std::atan2(dz, horiz);
				return true;
			}

			// For a point a_p in head space: how far to fit it (0 = untouched, 1 = fully), the band's spherical radii
			// at its elevation (or nearest band edge in the feather zone), and the skull radius at that band edge.
			[[nodiscard]] bool Evaluate(const RE::NiPoint3& a_p, Sample& a_out) const noexcept
			{
				std::size_t b0 = 0, b1 = 0;
				float       w0 = 0.0f, w1 = 0.0f, bandWeight = 0.0f, lowE = 0.0f, highE = 0.0f, elev = 0.0f;
				if (!LookupBins(a_p, b0, b1, w0, w1, bandWeight, lowE, highE, elev)) {
					return false;
				}

				if (elev >= lowE && elev <= highE) {
					float in0 = 0.0f, out0 = 0.0f, in1 = 0.0f, out1 = 0.0f;
					SampleBinAtElev(b0, elev, in0, out0);
					SampleBinAtElev(b1, elev, in1, out1);
					a_out.inBand = true;
					a_out.alpha = bandWeight;
					a_out.innerT = w0 * in0 + w1 * in1;
					a_out.outerT = w0 * out0 + w1 * out1;
					a_out.hasEdgeHeadT = false;
					a_out.edgeHeadT = 0.0f;
					return a_out.alpha > 1e-4f;
				}

				const bool  isLow = elev < lowE;
				const float dElev = isLow ? (lowE - elev) : (elev - highE);
				const float edgeIn = isLow ? (w0 * lowInnerT[b0] + w1 * lowInnerT[b1]) : (w0 * highInnerT[b0] + w1 * highInnerT[b1]);
				const float edgeOut = isLow ? (w0 * lowOuterT[b0] + w1 * lowOuterT[b1]) : (w0 * highOuterT[b0] + w1 * highOuterT[b1]);
				const float edgeRefR = hairOverCirclet ? edgeOut : edgeIn;
				const float arcDist = (std::max)(edgeRefR, 4.0f) * dElev;
				if (featherHeight <= 1e-4f || arcDist >= featherHeight) {
					return false;
				}

				const float u = arcDist / featherHeight;
				const float vertical = 1.0f - (3.0f * u * u - 2.0f * u * u * u);
				a_out.inBand = false;
				a_out.alpha = vertical * bandWeight;
				a_out.innerT = edgeIn;
				a_out.outerT = edgeOut;

				const bool  h0 = isLow ? hasLowHead[b0] : hasHighHead[b0];
				const bool  h1 = isLow ? hasLowHead[b1] : hasHighHead[b1];
				const float ht0 = isLow ? lowHeadT[b0] : highHeadT[b0];
				const float ht1 = isLow ? lowHeadT[b1] : highHeadT[b1];
				if (h0 && h1) {
					a_out.hasEdgeHeadT = true;
					a_out.edgeHeadT = w0 * ht0 + w1 * ht1;
				} else if (h0) {
					a_out.hasEdgeHeadT = true;
					a_out.edgeHeadT = ht0;
				} else if (h1) {
					a_out.hasEdgeHeadT = true;
					a_out.edgeHeadT = ht1;
				} else {
					a_out.hasEdgeHeadT = false;
					a_out.edgeHeadT = 0.0f;
				}
				return a_out.alpha > 1e-4f;
			}

			[[nodiscard]] bool SampleInBand(
				const RE::NiPoint3& a_p,
				float&              a_outInnerT,
				float&              a_outOuterT,
				float&              a_outWeight) const noexcept
			{
				std::size_t b0 = 0, b1 = 0;
				float       w0 = 0.0f, w1 = 0.0f, bandWeight = 0.0f, lowE = 0.0f, highE = 0.0f, elev = 0.0f;
				if (!LookupBins(a_p, b0, b1, w0, w1, bandWeight, lowE, highE, elev)) {
					return false;
				}
				if (bandWeight <= 0.1f || elev < lowE || elev > highE) {
					return false;
				}
				float in0 = 0.0f, out0 = 0.0f, in1 = 0.0f, out1 = 0.0f;
				SampleBinAtElev(b0, elev, in0, out0);
				SampleBinAtElev(b1, elev, in1, out1);
				a_outInnerT = w0 * in0 + w1 * in1;
				a_outOuterT = w0 * out0 + w1 * out1;
				a_outWeight = bandWeight;
				return true;
			}

			[[nodiscard]] float ArcDistFromBand(const RE::NiPoint3& a_p) const noexcept
			{
				std::size_t b0 = 0, b1 = 0;
				float       w0 = 0.0f, w1 = 0.0f, bandWeight = 0.0f, lowE = 0.0f, highE = 0.0f, elev = 0.0f;
				if (!LookupBins(a_p, b0, b1, w0, w1, bandWeight, lowE, highE, elev)) {
					return 1e30f;
				}
				if (elev >= lowE && elev <= highE) {
					return 0.0f;
				}
				const bool  isLow = elev < lowE;
				const float dElev = isLow ? (lowE - elev) : (elev - highE);
				const float edgeIn = isLow ? (w0 * lowInnerT[b0] + w1 * lowInnerT[b1]) : (w0 * highInnerT[b0] + w1 * highInnerT[b1]);
				const float edgeOut = isLow ? (w0 * lowOuterT[b0] + w1 * lowOuterT[b1]) : (w0 * highOuterT[b0] + w1 * highOuterT[b1]);
				const float edgeRefR = hairOverCirclet ? edgeOut : edgeIn;
				return (std::max)(edgeRefR, 4.0f) * dElev;
			}
		};

		constexpr float       kCircletElevStep = 0.015f;       // ~0.86 deg (~0.11 Skyrim units at R=7.5)
		constexpr std::size_t kCircletMaxRows = 128;
		constexpr float       kCircletMaxThickness = 2.5f;     // per-row cap along the cranium-normal ray
		constexpr std::size_t kCircletGapFillBins = 10;        // 20 degrees: hair eases back past the ends of an open circlet
		constexpr float       kCircletSkullSafeFloor = 0.08f;  // safe clearance outside scalp in Mode 1
		constexpr float       kCircletSkullTightFloor = 0.03f; // minimum scalp clearance when band sits close to skin

		CircletProfile BuildCircletProfile(
			const HelmetBVH&             a_circletBVH,
			const std::vector<Triangle>& a_circletTris,
			const HelmetBVH&             a_headBVH,
			const RE::NiPoint3&          a_origin,
			bool                         a_hairOverCirclet,
			float                        a_featherHeight)
		{
			constexpr std::size_t kBins = CircletProfile::kBins;

			CircletProfile profile;
			profile.origin = a_origin;
			profile.featherHeight = a_featherHeight;
			profile.hairOverCirclet = a_hairOverCirclet;
			if (a_circletBVH.Empty() || a_circletTris.empty()) {
				return profile;
			}

			float minE = 1e30f;
			float maxE = -1e30f;
			for (const auto& tri : a_circletTris) {
				for (const RE::NiPoint3& v : { tri.v0, tri.v1, tri.v2 }) {
					const float dx = v.x - a_origin.x;
					const float dy = v.y - a_origin.y;
					const float dz = v.z - a_origin.z;
					const float horiz = std::sqrt(dx * dx + dy * dy);
					if (horiz < 0.25f) {
						continue;
					}
					const float e = std::atan2(dz, horiz);
					minE = (std::min)(minE, e);
					maxE = (std::max)(maxE, e);
				}
			}
			if (minE > maxE) {
				return profile;
			}
			minE = std::clamp(minE - 0.01f, -1.5f, 1.5f);
			maxE = std::clamp(maxE + 0.01f, -1.5f, 1.5f);
			if (maxE <= minE + 1e-4f) {
				minE = std::clamp(minE - 0.02f, -1.5f, 1.5f);
				maxE = std::clamp(maxE + 0.02f, -1.5f, 1.5f);
			}

			const std::size_t rows = std::clamp<std::size_t>(
				static_cast<std::size_t>(std::ceil((maxE - minE) / kCircletElevStep)) + 1,
				2,
				kCircletMaxRows);
			const float elevStep = (maxE - minE) / static_cast<float>(rows - 1);
			profile.minElev = minE;
			profile.maxElev = maxE;
			profile.elevStep = elevStep;
			profile.rows = rows;
			profile.cellInnerT.assign(kBins * rows, -1.0f);
			profile.cellOuterT.assign(kBins * rows, -1.0f);

			for (std::size_t b = 0; b < kBins; ++b) {
				const float angle = (static_cast<float>(b) + 0.5f) * (CircletProfile::kTwoPi / static_cast<float>(kBins));
				const float cosA = std::cos(angle);
				const float sinA = std::sin(angle);

				std::size_t lowRow = rows;
				std::size_t highRow = 0;
				for (std::size_t r = 0; r < rows; ++r) {
					const float        elev = minE + static_cast<float>(r) * elevStep;
					const float        cosE = std::cos(elev);
					const RE::NiPoint3 dir(cosE * cosA, cosE * sinA, std::sin(elev));
					float              tIn = 0.0f;
					float              tOut = 0.0f;
					if (a_circletBVH.IntersectClosest(a_origin, dir, kMinHitDist, 64.0f, tIn)) {
						const float rawOut = a_circletBVH.IntersectFarthest(a_origin, dir, kMinHitDist, 64.0f, tOut) ? tOut : tIn;
						const std::size_t idx = profile.CellIndex(b, r);
						profile.cellInnerT[idx] = tIn;
						profile.cellOuterT[idx] = (std::min)(rawOut, tIn + kCircletMaxThickness);
						lowRow = (std::min)(lowRow, r);
						highRow = (std::max)(highRow, r);
					}
				}
				if (lowRow > highRow) {
					continue;
				}

				// Fill any internal filigree gap rows strictly between lowRow and highRow by linear interpolation.
				std::size_t prevHit = lowRow;
				for (std::size_t r = lowRow + 1; r <= highRow; ++r) {
					if (profile.cellInnerT[profile.CellIndex(b, r)] >= 0.0f) {
						if (r > prevHit + 1) {
							const std::size_t iPrev = profile.CellIndex(b, prevHit);
							const std::size_t iCurr = profile.CellIndex(b, r);
							const float       span = static_cast<float>(r - prevHit);
							for (std::size_t g = prevHit + 1; g < r; ++g) {
								const float       t = static_cast<float>(g - prevHit) / span;
								const std::size_t iGap = profile.CellIndex(b, g);
								profile.cellInnerT[iGap] = (1.0f - t) * profile.cellInnerT[iPrev] + t * profile.cellInnerT[iCurr];
								profile.cellOuterT[iGap] = (1.0f - t) * profile.cellOuterT[iPrev] + t * profile.cellOuterT[iCurr];
							}
						}
						prevHit = r;
					}
				}

				const float lowE = minE + static_cast<float>(lowRow) * elevStep;
				const float highE = minE + static_cast<float>(highRow) * elevStep;
				const std::size_t iLow = profile.CellIndex(b, lowRow);
				const std::size_t iHigh = profile.CellIndex(b, highRow);

				profile.lowElev[b] = lowE;
				profile.highElev[b] = highE;
				profile.lowInnerT[b] = profile.cellInnerT[iLow];
				profile.lowOuterT[b] = profile.cellOuterT[iLow];
				profile.highInnerT[b] = profile.cellInnerT[iHigh];
				profile.highOuterT[b] = profile.cellOuterT[iHigh];

				if (!a_headBVH.Empty()) {
					const float        cosLow = std::cos(lowE);
					const RE::NiPoint3 dirLow(cosLow * cosA, cosLow * sinA, std::sin(lowE));
					float              tHead = 0.0f;
					if (a_headBVH.IntersectFarthest(a_origin, dirLow, kMinHitDist, 64.0f, tHead)) {
						profile.lowHeadT[b] = tHead;
						profile.hasLowHead[b] = true;
					}
					const float        cosHigh = std::cos(highE);
					const RE::NiPoint3 dirHigh(cosHigh * cosA, cosHigh * sinA, std::sin(highE));
					if (a_headBVH.IntersectFarthest(a_origin, dirHigh, kMinHitDist, 64.0f, tHead)) {
						profile.highHeadT[b] = tHead;
						profile.hasHighHead[b] = true;
					}
				}

				profile.weight[b] = 1.0f;
				profile.hasBand[b] = true;
				profile.hasValues[b] = true;
				profile.srcBin[b] = b;
				++profile.bandBins;
			}

			if (profile.bandBins == 0) {
				return profile;
			}
			profile.valid = true;

			// One circular smoothing pass over the band, keeping sharp elevation changes (ornaments, open ends).
			{
				const auto lowE = profile.lowElev;
				const auto highE = profile.highElev;
				const auto lowIn = profile.lowInnerT;
				const auto lowOut = profile.lowOuterT;
				const auto lowH = profile.lowHeadT;
				const auto hasLowH = profile.hasLowHead;
				const auto highIn = profile.highInnerT;
				const auto highOut = profile.highOuterT;
				const auto highH = profile.highHeadT;
				const auto hasHighH = profile.hasHighHead;
				const auto oldCellIn = profile.cellInnerT;
				const auto oldCellOut = profile.cellOuterT;

				for (std::size_t b = 0; b < kBins; ++b) {
					if (!profile.hasBand[b]) {
						continue;
					}
					const std::size_t prev = (b + kBins - 1) % kBins;
					const std::size_t next = (b + 1) % kBins;
					const bool        usePrev = profile.hasBand[prev] &&
					                     std::abs(lowE[prev] - lowE[b]) < 0.15f &&
					                     std::abs(highE[prev] - highE[b]) < 0.15f;
					const bool        useNext = profile.hasBand[next] &&
					                     std::abs(lowE[next] - lowE[b]) < 0.15f &&
					                     std::abs(highE[next] - highE[b]) < 0.15f;

					float sumLowE = lowE[b] * 2.0f;
					float sumHighE = highE[b] * 2.0f;
					float sumLowIn = lowIn[b] * 2.0f;
					float sumLowOut = lowOut[b] * 2.0f;
					float sumHighIn = highIn[b] * 2.0f;
					float sumHighOut = highOut[b] * 2.0f;
					float w = 2.0f;

					float sumLowH = hasLowH[b] ? lowH[b] * 2.0f : 0.0f;
					float wLowH = hasLowH[b] ? 2.0f : 0.0f;
					float sumHighH = hasHighH[b] ? highH[b] * 2.0f : 0.0f;
					float wHighH = hasHighH[b] ? 2.0f : 0.0f;

					const auto addBin = [&](std::size_t a_n) {
						sumLowE += lowE[a_n];
						sumHighE += highE[a_n];
						sumLowIn += lowIn[a_n];
						sumLowOut += lowOut[a_n];
						sumHighIn += highIn[a_n];
						sumHighOut += highOut[a_n];
						w += 1.0f;
						if (hasLowH[a_n]) {
							sumLowH += lowH[a_n];
							wLowH += 1.0f;
						}
						if (hasHighH[a_n]) {
							sumHighH += highH[a_n];
							wHighH += 1.0f;
						}
					};
					if (usePrev) addBin(prev);
					if (useNext) addBin(next);

					profile.lowElev[b] = sumLowE / w;
					profile.highElev[b] = sumHighE / w;
					profile.lowInnerT[b] = sumLowIn / w;
					profile.lowOuterT[b] = sumLowOut / w;
					profile.highInnerT[b] = sumHighIn / w;
					profile.highOuterT[b] = sumHighOut / w;
					if (wLowH > 0.0f) {
						profile.lowHeadT[b] = sumLowH / wLowH;
						profile.hasLowHead[b] = true;
					}
					if (wHighH > 0.0f) {
						profile.highHeadT[b] = sumHighH / wHighH;
						profile.hasHighHead[b] = true;
					}

					for (std::size_t r = 0; r < rows; ++r) {
						const std::size_t idx = profile.CellIndex(b, r);
						if (oldCellIn[idx] < 0.0f) {
							continue;
						}
						float sIn = oldCellIn[idx] * 2.0f;
						float sOut = oldCellOut[idx] * 2.0f;
						float cw = 2.0f;
						if (usePrev) {
							const std::size_t ip = profile.CellIndex(prev, r);
							if (oldCellIn[ip] >= 0.0f) {
								sIn += oldCellIn[ip];
								sOut += oldCellOut[ip];
								cw += 1.0f;
							}
						}
						if (useNext) {
							const std::size_t in = profile.CellIndex(next, r);
							if (oldCellIn[in] >= 0.0f) {
								sIn += oldCellIn[in];
								sOut += oldCellOut[in];
								cw += 1.0f;
							}
						}
						profile.cellInnerT[idx] = sIn / cw;
						profile.cellOuterT[idx] = sOut / cw;
					}
				}
			}

			// Past the ends of an open circlet, ease the fit out over a few bins instead of stopping at a step.
			const auto hasBand = profile.hasBand;
			for (std::size_t b = 0; b < kBins; ++b) {
				if (hasBand[b]) {
					continue;
				}
				for (std::size_t d = 1; d <= kCircletGapFillBins; ++d) {
					const std::size_t prev = (b + kBins - d) % kBins;
					const std::size_t next = (b + d) % kBins;
					const std::size_t src = hasBand[prev] ? prev : (hasBand[next] ? next : kBins);
					if (src == kBins) {
						continue;
					}
					const float u = static_cast<float>(d) / static_cast<float>(kCircletGapFillBins + 1);
					profile.lowElev[b] = profile.lowElev[src];
					profile.highElev[b] = profile.highElev[src];
					profile.lowInnerT[b] = profile.lowInnerT[src];
					profile.lowOuterT[b] = profile.lowOuterT[src];
					profile.lowHeadT[b] = profile.lowHeadT[src];
					profile.hasLowHead[b] = profile.hasLowHead[src];
					profile.highInnerT[b] = profile.highInnerT[src];
					profile.highOuterT[b] = profile.highOuterT[src];
					profile.highHeadT[b] = profile.highHeadT[src];
					profile.hasHighHead[b] = profile.hasHighHead[src];
					profile.weight[b] = 1.0f - (3.0f * u * u - 2.0f * u * u * u);
					profile.hasValues[b] = true;
					profile.srcBin[b] = src;
					break;
				}
			}
			return profile;
		}

		// Applies the circlet fit after the helmet push (a_push, for a_vHead), along a spherical ray from the
		// cranium center. Circlet over hair: moves hair in under the band, never into the scalp unless the band itself
		// sits on the skin. Hair over circlet: moves hair out past the band, but never out through the helmet or hood.
		VertexPushResult ApplyCircletFit(
			const RE::NiPoint3&     a_vHead,
			const VertexPushResult& a_push,
			const CircletProfile&   a_profile,
			const HelmetBVH&        a_headBVH,
			const HelmetBVH&        a_helmetBVH,
			float                   a_margin)
		{
			const RE::NiPoint3 p = a_push.pushed ? a_push.newHeadPos : a_vHead;
			const RE::NiPoint3 vec = p - a_profile.origin;
			const float        dist = vec.Length();
			if (dist < kMinRayDist) {
				return a_push;
			}

			CircletProfile::Sample sample;
			if (!a_profile.Evaluate(p, sample)) {
				return a_push;
			}

			const RE::NiPoint3& rayOrigin = a_profile.origin;
			const RE::NiPoint3  dir = vec / dist;
			float               tHead = 0.0f;
			const bool          hasHeadHit = !a_headBVH.Empty() &&
			                        a_headBVH.IntersectFarthest(rayOrigin, dir, kMinHitDist, 64.0f, tHead);

			float newDist = dist;
			bool  skullClamped = false;
			if (!a_profile.hairOverCirclet) {
				if (hasHeadHit && dist <= tHead) {
					return a_push;
				}

				float target = sample.innerT - a_margin;
				if (!sample.inBand && hasHeadHit && sample.hasEdgeHeadT) {
					const float edgeTarget = (std::max)(sample.innerT - a_margin, sample.edgeHeadT + kCircletSkullSafeFloor);
					const float edgeClearance = (std::max)(edgeTarget - sample.edgeHeadT, kCircletSkullSafeFloor);
					target = tHead + edgeClearance;
				}

				if (hasHeadHit) {
					float floor = tHead + kCircletSkullSafeFloor;
					if (sample.inBand && sample.outerT > tHead + kCircletSkullTightFloor && sample.outerT < floor + 0.05f) {
						floor = (std::max)(tHead + kCircletSkullTightFloor, sample.outerT - 0.05f);
					}
					floor = (std::min)(floor, dist);
					if (target < floor) {
						target = floor;
						skullClamped = true;
					}
				}

				target = (std::max)(target, kMinRadius);
				if (target >= dist) {
					return a_push;
				}
				newDist = dist - sample.alpha * (dist - target);
			} else {
				float target = sample.outerT + a_margin;
				if (!sample.inBand && hasHeadHit && sample.hasEdgeHeadT) {
					const float edgeClearance = (std::max)((sample.outerT + a_margin) - sample.edgeHeadT, 0.0f);
					target = tHead + edgeClearance;
				}
				if (dist >= target) {
					return a_push;
				}
				newDist = dist + sample.alpha * (target - dist);
				float hitT = 0.0f;
				if (!a_helmetBVH.Empty() && a_helmetBVH.IntersectClosest(rayOrigin, dir, kMinHitDist, newDist + a_margin, hitT)) {
					newDist = (std::max)(dist, (std::min)(newDist, hitT - a_margin));
				}
			}

			if (std::abs(newDist - dist) < 1e-4f) {
				return a_push;
			}
			VertexPushResult res = a_push;
			res.newHeadPos = rayOrigin + dir * newDist;
			res.pushDist = (res.newHeadPos - a_vHead).Length();
			res.pushed = true;
			res.circlet = true;
			res.skullClamped = res.skullClamped || skullClamped;
			return res;
		}

		std::vector<std::uint16_t> CollectShapeTriangleIndices(RE::BSGeometry* a_geom, std::uint32_t a_vertCount)
		{
			std::vector<std::uint16_t> outIndices;
			if (!a_geom || a_vertCount == 0) {
				return outIndices;
			}

			const auto& geomData = a_geom->GetGeometryRuntimeData();
			const auto* skinInst = geomData.skinInstance.get();
			const auto* skinPart = skinInst ? skinInst->skinPartition.get() : nullptr;

			std::unordered_set<const RE::BSGraphics::TriShape*> seenTD;
			auto appendTD = [&](
								RE::BSGraphics::TriShape* a_td,
								const std::uint16_t*      a_triList,
								const std::uint16_t*      a_vertexMap,
								std::uint16_t             a_partVerts,
								std::uint16_t             a_partTris) {
				if (!a_td || !a_td->indexBuffer || !seenTD.insert(a_td).second) {
					return;
				}
				REX::W32::D3D11_BUFFER_DESC ibDesc{};
				reinterpret_cast<REX::W32::ID3D11Buffer*>(a_td->indexBuffer)->GetDesc(&ibDesc);
				const std::uint32_t ibBytes = ibDesc.byteWidth;
				if (ibBytes < 6 || (ibBytes % sizeof(std::uint16_t)) != 0) {
					return;
				}
				const std::uint32_t  totalIdxCount = ibBytes / sizeof(std::uint16_t);
				const std::uint16_t* safeTriList =
					(a_triList && static_cast<std::uint32_t>(a_partTris) * 3u >= totalIdxCount) ? a_triList : nullptr;
				std::vector<std::uint16_t> partIndices = BuildGlobalPartitionIndices(
					a_td->rawIndexData,
					safeTriList,
					a_vertexMap,
					a_partVerts,
					totalIdxCount,
					a_vertCount);
				if (partIndices.size() == totalIdxCount) {
					outIndices.insert(outIndices.end(), partIndices.begin(), partIndices.end());
				}
			};

			if (skinPart && skinPart->partitions.data() && skinPart->numPartitions > 0) {
				const auto*         parts = skinPart->partitions.data();
				const std::uint32_t numParts = (std::min)(skinPart->numPartitions, 256u);
				for (std::uint32_t p = 0; p < numParts; ++p) {
					const auto& part = parts[p];
					appendTD(part.buffData, part.triList, part.vertexMap, part.vertices, part.triangles);
				}
			}
			if (auto* rd = geomData.rendererData) {
				appendTD(rd, nullptr, nullptr, 0, 0);
			}
			return outIndices;
		}

		struct CircletStraddleResult
		{
			std::vector<bool> adjusted;
			std::uint32_t     adjustedCount{ 0 };
		};

		CircletStraddleResult ApplyCircletTriangleClearance(
			const CircletProfile&             a_profile,
			const HelmetBVH&                  a_headBVH,
			const HelmetBVH&                  a_helmetBVH,
			float                             a_margin,
			const std::vector<std::uint16_t>& a_indices,
			std::vector<RE::NiPoint3>&        a_fittedHead,
			const std::vector<bool>&          a_valid)
		{
			CircletStraddleResult out;
			const std::size_t     vertCount = a_fittedHead.size();
			const std::size_t     triCount = a_indices.size() / 3;
			if (!a_profile.valid || vertCount == 0 || triCount == 0 || a_valid.size() < vertCount) {
				return out;
			}

			const float influenceArc = (std::max)(a_profile.featherHeight, 3.0f);
			std::vector<float> vertArcDist(vertCount, 1e30f);
			for (std::size_t v = 0; v < vertCount; ++v) {
				if (a_valid[v]) {
					vertArcDist[v] = a_profile.ArcDistFromBand(a_fittedHead[v]);
				}
			}

			std::vector<float> extraDelta(vertCount, 0.0f);
			std::vector<float> maxEdgeLen(vertCount, 0.0f);

			const auto testSample = [&](const RE::NiPoint3& a_s, float a_edgeLen, std::initializer_list<std::size_t> a_verts) {
				float inT = 0.0f, outT = 0.0f, bandW = 0.0f;
				if (!a_profile.SampleInBand(a_s, inT, outT, bandW)) {
					return;
				}
				const float distS = (a_s - a_profile.origin).Length();
				if (a_profile.hairOverCirclet) {
					const float need = outT + a_margin - distS;
					if (need > 0.01f) {
						const float push = (std::min)(need * bandW * 1.05f, 3.0f);
						for (const std::size_t v : a_verts) {
							if (vertArcDist[v] <= influenceArc) {
								extraDelta[v] = (std::max)(extraDelta[v], push);
							}
						}
					}
				} else {
					const float poke = distS - (outT - 0.08f);
					if (poke > 0.01f) {
						const float pull = (std::min)(poke * bandW, 3.0f);
						for (const std::size_t v : a_verts) {
							if (vertArcDist[v] <= influenceArc) {
								extraDelta[v] = (std::max)(extraDelta[v], pull);
								maxEdgeLen[v] = (std::max)(maxEdgeLen[v], a_edgeLen);
							}
						}
					}
				}
			};

			for (std::size_t t = 0; t < triCount; ++t) {
				const std::size_t i0 = a_indices[t * 3 + 0];
				const std::size_t i1 = a_indices[t * 3 + 1];
				const std::size_t i2 = a_indices[t * 3 + 2];
				if (i0 >= vertCount || i1 >= vertCount || i2 >= vertCount ||
				    !a_valid[i0] || !a_valid[i1] || !a_valid[i2] ||
				    (i0 == i1 && i1 == i2)) {
					continue;
				}
				if (vertArcDist[i0] > influenceArc && vertArcDist[i1] > influenceArc && vertArcDist[i2] > influenceArc) {
					continue;
				}

				const RE::NiPoint3& p0 = a_fittedHead[i0];
				const RE::NiPoint3& p1 = a_fittedHead[i1];
				const RE::NiPoint3& p2 = a_fittedHead[i2];
				const float         l01 = (p1 - p0).Length();
				const float         l12 = (p2 - p1).Length();
				const float         l20 = (p0 - p2).Length();
				if (l01 > 8.0f || l12 > 8.0f || l20 > 8.0f) {
					continue;
				}

				for (const float u : { 0.25f, 0.50f, 0.75f }) {
					testSample(p0 + (p1 - p0) * u, l01, { i0, i1 });
					testSample(p1 + (p2 - p1) * u, l12, { i1, i2 });
					testSample(p2 + (p0 - p2) * u, l20, { i2, i0 });
				}
				const float maxL = (std::max)({ l01, l12, l20 });
				testSample((p0 + p1 + p2) * (1.0f / 3.0f), maxL, { i0, i1, i2 });
			}

			for (std::size_t v = 0; v < vertCount; ++v) {
				if (extraDelta[v] <= 1e-4f || !a_valid[v]) {
					continue;
				}
				const RE::NiPoint3 vec = a_fittedHead[v] - a_profile.origin;
				const float        dist = vec.Length();
				if (dist < kMinRayDist) {
					continue;
				}
				const RE::NiPoint3 dir = vec / dist;
				float              newDist = dist;
				if (a_profile.hairOverCirclet) {
					newDist = dist + extraDelta[v];
					float hitT = 0.0f;
					if (!a_helmetBVH.Empty() && a_helmetBVH.IntersectClosest(a_profile.origin, dir, kMinHitDist, newDist + a_margin, hitT)) {
						newDist = (std::max)(dist, (std::min)(newDist, hitT - a_margin));
					}
				} else {
					newDist = dist - extraDelta[v];
					float floor = kMinRadius;
					float tHead = 0.0f;
					if (!a_headBVH.Empty() && a_headBVH.IntersectFarthest(a_profile.origin, dir, kMinHitDist, 64.0f, tHead)) {
						const float L = maxEdgeLen[v];
						const float sag = (L * L) / (8.0f * (std::max)(tHead, 4.0f));
						floor = tHead + kCircletSkullSafeFloor + sag;
					}
					floor = (std::min)(floor, dist);
					newDist = (std::max)(newDist, floor);
				}

				if (std::abs(newDist - dist) > 1e-4f) {
					a_fittedHead[v] = a_profile.origin + dir * newDist;
					if (out.adjusted.empty()) {
						out.adjusted.assign(vertCount, false);
					}
					out.adjusted[v] = true;
					++out.adjustedCount;
				}
			}
			return out;
		}

		enum class HairTrimMode : std::uint8_t
		{
			kHoodCut,    // Hood Mode: cull back/shoulder hair below fixed cut planes around the skull origin
			kOpenHelmet  // Open helmet: cull hair that would show through the helmet shell
		};

		// Fitted (pushed) rest-pose positions in head-bone space, per hair geometry, indexed like its vertex buffer.
		using FittedHairPositions = std::unordered_map<const RE::BSGeometry*, std::vector<RE::NiPoint3>>;
		using PinnedVertices = std::unordered_map<const RE::BSGeometry*, std::vector<std::uint32_t>>;

		struct HairTrimParams
		{
			HairTrimMode     mode{ HairTrimMode::kHoodCut };
			RE::NiPoint3     origin;
			const HelmetBVH* helmetBVH{ nullptr };  // kOpenHelmet only, as are the fields below
			// Hide hair triangles that still reach outside the shell after the push (any hair), so none shows through.
			bool                       hideOutsideShell{ false };
			const FittedHairPositions* fittedHeadPos{ nullptr };
			const HelmetBVH*           headBVH{ nullptr };     // set with hideOutsideShell
			const BrokenShellEdge*     brokenEdge{ nullptr };  // set with hideOutsideShell
			// Vertices the fit had to leave unpushed (see HairBaseTracking.h): their triangles would stretch out through
			// the headgear, so they are hidden. Any mode; needs no helmetBVH.
			const PinnedVertices* pinned{ nullptr };
			bool                       keepHairInOpenings{ false };  // see FindTrianglesOutsideShell
			// Hide all SMP hair under the shell, except within coveredCullDepth of uncovered hair.
			bool  cullDeepCoveredSmp{ false };
			float coveredCullDepth{ 0.0f };
			// kOpenHelmet: the solve's scene key, to reuse cached cover tests (see FitHasher); 0 disables the cache.
			std::uint64_t  sceneKey{ 0 };
			FitCacheStats* cacheStats{ nullptr };
		};

		constexpr float kOutsideShellTolerance = 0.02f;

		// True when the helmet shell lies between the skull axis and a_p on the ray EvaluateVertexPush casts through
		// it: a_p is outside the helmet, where it shows through the shell. Closed ear openings do not count, nor does shell
		// close to the edge of a broken helmet (a_brokenEdge): hair laps over it there, and hiding it bares the scalp.
		// Nor does a lining under the skin, when a_p is still under the layer over it.
		bool IsOutsideHelmetShell(
			const RE::NiPoint3&    a_p,
			const RE::NiPoint3&    a_origin,
			const HelmetBVH&       a_helmetBVH,
			const HelmetBVH&       a_headBVH,
			const BrokenShellEdge& a_brokenEdge) noexcept
		{
			const RE::NiPoint3 rayOrigin(a_origin.x, a_origin.y, (std::min)(a_origin.z, a_p.z));
			const RE::NiPoint3 vec = a_p - rayOrigin;
			const float        dist = vec.Length();
			if (dist < kMinRayDist || dist - kOutsideShellTolerance <= kMinHitDist) {
				return false;
			}
			const RE::NiPoint3 dir = vec / dist;
			float              hitT = 0.0f;
			if (!a_helmetBVH.IntersectClosest(rayOrigin, dir, kMinHitDist, dist - kOutsideShellTolerance, hitT)) {
				return false;
			}
			float skinT = 0.0f;
			float outerT = 0.0f;
			if (a_helmetBVH.IntersectClosest(rayOrigin, dir, dist - kOutsideShellTolerance, 64.0f, outerT) &&  // else nothing is over a_p
				!a_headBVH.Empty() && a_headBVH.IntersectFarthest(rayOrigin, dir, kMinHitDist, 64.0f, skinT) && hitT <= skinT + kUnderSkin &&
				IsLiningUnderSkin(a_helmetBVH, rayOrigin, dir, skinT, false, outerT)) {
				if (outerT >= dist - kOutsideShellTolerance) {
					return false;
				}
				hitT = outerT;
			}
			return (a_brokenEdge.samples.empty() || a_brokenEdge.Distance(rayOrigin + dir * hitT) >= kBrokenEdgeLap);
		}

		// Runs a_fn(begin, end) over [0, a_count) on up to 6 threads (one when a_count is small). a_fn must only read
		// shared data and write its own range.
		template <class Fn>
		void ParallelForRanges(std::size_t a_count, std::size_t a_minPerThread, Fn&& a_fn)
		{
			const std::size_t hw = static_cast<std::size_t>(std::thread::hardware_concurrency());
			const std::size_t maxWorkers = (std::min)((std::max)(std::size_t{ 1 }, hw / 2), std::size_t{ 6 });
			const std::size_t threads = (std::min)(maxWorkers, (std::max)(std::size_t{ 1 }, a_count / (std::max)(a_minPerThread, std::size_t{ 1 })));
			if (threads <= 1) {
				a_fn(std::size_t{ 0 }, a_count);
				return;
			}
			const std::size_t        per = (a_count + threads - 1) / threads;
			std::vector<std::thread> workers;
			workers.reserve(threads - 1);
			for (std::size_t w = 1; w < threads; ++w) {
				const std::size_t begin = (std::min)(w * per, a_count);
				const std::size_t end = (std::min)(begin + per, a_count);
				workers.emplace_back([&a_fn, begin, end]() { a_fn(begin, end); });
			}
			a_fn(std::size_t{ 0 }, (std::min)(per, a_count));
			for (auto& w : workers) {
				w.join();
			}
		}

		// Per fitted vertex, 1 when it lies outside the helmet shell (unreadable vertices count as inside).
		std::vector<std::uint8_t> FindVerticesOutsideShell(
			const std::vector<RE::NiPoint3>& a_fitted,
			const std::vector<bool>&         a_valid,
			const RE::NiPoint3&              a_origin,
			const HelmetBVH&                 a_helmetBVH,
			const HelmetBVH&                 a_headBVH,
			const BrokenShellEdge&           a_brokenEdge)
		{
			const std::size_t         vertCount = (std::min)(a_fitted.size(), a_valid.size());
			std::vector<std::uint8_t> vertOutside(vertCount, 0);
			ParallelForRanges(vertCount, 1024, [&](std::size_t a_begin, std::size_t a_end) {
				for (std::size_t v = a_begin; v < a_end; ++v) {
					vertOutside[v] = a_valid[v] && IsOutsideHelmetShell(a_fitted[v], a_origin, a_helmetBVH, a_headBVH, a_brokenEdge) ? 1 : 0;
				}
			});
			return vertOutside;
		}

		enum class ShellSide : std::uint8_t
		{
			kOpen,    // no metal on the ray through the point: it shows in an opening of the helmet
			kUnder,   // under the metal
			kThrough  // sticks out through the metal
		};

		// True when a_p shows in an opening: no metal lies on the ray through it, inside it or close outside it.
		bool IsInOpening(const RE::NiPoint3& a_p, const RE::NiPoint3& a_origin, const HelmetBVH& a_helmetBVH) noexcept
		{
			const RE::NiPoint3 rayOrigin(a_origin.x, a_origin.y, (std::min)(a_origin.z, a_p.z));
			const RE::NiPoint3 vec = a_p - rayOrigin;
			const float        dist = vec.Length();
			float              hitT = 0.0f;
			return dist >= kMinRayDist && !a_helmetBVH.IntersectClosest(rayOrigin, vec / dist, kMinHitDist, dist + kOuterMetalReach, hitT);
		}

		// For a triangle at the edge of an opening, such as an eye slot: true when more of it sticks out through the metal
		// than shows in the opening. Hiding it then removes more of what is wrong than of what should be seen. Always
		// true for a triangle that shows in no opening and sticks out anywhere: hiding it costs nothing. a_sideOf gives the
		// ShellSide of a point.
		template <class Fn>
		bool IsMostlyThrough(const RE::NiPoint3& a_p0, const RE::NiPoint3& a_p1, const RE::NiPoint3& a_p2, Fn&& a_sideOf)
		{
			// Most triangles lie well inside an opening or well under the metal: a few points tell.
			const RE::NiPoint3 few[] = { a_p0, a_p1, a_p2, (a_p0 + a_p1) * 0.5f, (a_p1 + a_p2) * 0.5f, (a_p2 + a_p0) * 0.5f, (a_p0 + a_p1 + a_p2) / 3.0f };
			const auto         first = a_sideOf(few[0]);
			if ((first == ShellSide::kOpen || first == ShellSide::kUnder) &&
				std::all_of(std::begin(few) + 1, std::end(few), [&](const RE::NiPoint3& a_p) { return a_sideOf(a_p) == first; })) {
				return false;
			}

			constexpr int kSteps = 8;
			int           open = 0;
			int           through = 0;
			for (int i = 0; i <= kSteps; ++i) {
				for (int j = 0; i + j <= kSteps; ++j) {
					const float u = static_cast<float>(i) / kSteps;
					const float v = static_cast<float>(j) / kSteps;
					const auto  side = a_sideOf(a_p0 * (1.0f - u - v) + a_p1 * u + a_p2 * v);
					open += side == ShellSide::kOpen;
					through += side == ShellSide::kThrough;
				}
			}
			return through > open;
		}

		// Per triangle of a_indices (shape-global, 3 per triangle), 1 when the fitted hair reaches outside the helmet
		// shell: at a corner (a_vertOutside), an edge midpoint or the centre. Triangles touching an unreadable vertex
		// are left drawn. With a_keepInOpenings, so are those that show in an opening more than they stick out: a dent
		// beside the opening would bare the skin there.
		std::vector<std::uint8_t> FindTrianglesOutsideShell(
			const std::vector<std::uint16_t>& a_indices,
			const std::vector<RE::NiPoint3>&  a_fitted,
			const std::vector<bool>&          a_valid,
			const std::vector<std::uint8_t>&  a_vertOutside,
			const RE::NiPoint3&               a_origin,
			const HelmetBVH&                  a_helmetBVH,
			const HelmetBVH&                  a_headBVH,
			const BrokenShellEdge&            a_brokenEdge,
			bool                              a_keepInOpenings)
		{
			const std::size_t triCount = a_indices.size() / 3;
			const std::size_t vertCount = (std::min)({ a_fitted.size(), a_valid.size(), a_vertOutside.size() });
			const auto&       vertOutside = a_vertOutside;

			std::vector<std::uint8_t> triOutside(triCount, 0);
			ParallelForRanges(triCount, 1024, [&](std::size_t a_begin, std::size_t a_end) {
				for (std::size_t t = a_begin; t < a_end; ++t) {
					const std::size_t i0 = a_indices[t * 3 + 0];
					const std::size_t i1 = a_indices[t * 3 + 1];
					const std::size_t i2 = a_indices[t * 3 + 2];
					if (i0 >= vertCount || i1 >= vertCount || i2 >= vertCount || !a_valid[i0] || !a_valid[i1] || !a_valid[i2] ||
					    (i0 == i1 && i1 == i2)) {
						continue;
					}
					const RE::NiPoint3& p0 = a_fitted[i0];
					const RE::NiPoint3& p1 = a_fitted[i1];
					const RE::NiPoint3& p2 = a_fitted[i2];
					const auto          isOutside = [&](const RE::NiPoint3& a_p) {
                        return IsOutsideHelmetShell(a_p, a_origin, a_helmetBVH, a_headBVH, a_brokenEdge);
					};
					if (!(vertOutside[i0] || vertOutside[i1] || vertOutside[i2] || isOutside((p0 + p1) * 0.5f) || isOutside((p1 + p2) * 0.5f) ||
							isOutside((p2 + p0) * 0.5f) || isOutside((p0 + p1 + p2) / 3.0f))) {
						continue;
					}
					triOutside[t] = !a_keepInOpenings || IsMostlyThrough(p0, p1, p2, [&](const RE::NiPoint3& a_p) {
						return isOutside(a_p) ? ShellSide::kThrough : IsInOpening(a_p, a_origin, a_helmetBVH) ? ShellSide::kOpen : ShellSide::kUnder;
					});
				}
			});
			return triOutside;
		}

		bool IsArmorDestructionLoaded()
		{
			static const bool loaded = REX::W32::GetModuleHandleW(L"ProceduralArmorDestruction.dll") != nullptr;
			return loaded;
		}

		enum class VertexCover : std::uint8_t
		{
			kUnknown,  // position unreadable; never culled and never keeps neighbours drawn
			kOpen,
			kCovered
		};

		// Covered means the helmet shell lies on the ray EvaluateVertexPush casts for this vertex (from the skull axis
		// through the vertex): the vertex is under the helmet, or outside it where the solver pushes it under.
		// With a_closedOpenings, a ray leaving through a closed ear opening or an eye hole counts as covered too; the SMP lock
		// passes it so hair there cannot swing out, the cull does not, since that hair is still seen through the opening.
		VertexCover ClassifyHeadgearCover(
			const RE::NiPoint3&    a_vHead,
			const RE::NiPoint3&    a_origin,
			const HelmetBVH&       a_helmetBVH,
			const HelmetCoverGrid* a_closedOpenings = nullptr) noexcept
		{
			const RE::NiPoint3 rayOrigin(a_origin.x, a_origin.y, (std::min)(a_origin.z, a_vHead.z));
			const RE::NiPoint3 vec = a_vHead - rayOrigin;
			const float        distV = vec.Length();
			if (distV < kMinRayDist) {
				return VertexCover::kOpen;  // on the skull axis (inside the head): leave it alone
			}
			float hitT = 0.0f;
			if (a_helmetBVH.IntersectClosest(rayOrigin, vec / distV, kMinHitDist, 64.0f, hitT)) {
				return VertexCover::kCovered;
			}
			return a_closedOpenings &&
			               (a_closedOpenings->LookupClosedOpening(a_vHead, a_origin, hitT) || a_closedOpenings->IsSet(a_closedOpenings->enclosed, a_vHead, a_origin))
			           ? VertexCover::kCovered
			           : VertexCover::kOpen;
		}

		// Returns, per vertex, whether it is covered with no open vertex within a_depth (rest pose, head space).
		// Covered vertices next to open hair stay drawn, so strands leaving the helmet do not start at a visible cut.
		// Spatial hash over some of a shape's vertices, answering "nearest stored vertex within r" for r up to the
		// cell size (the 27 cells around a point then hold every vertex that close).
		class VertexHashGrid
		{
		public:
			explicit VertexHashGrid(float a_cellSize) noexcept :
				_invCell(1.0f / a_cellSize)
			{}

			void Add(const RE::NiPoint3& a_p, std::uint32_t a_idx)
			{
				_cells[Key(Cell(a_p.x), Cell(a_p.y), Cell(a_p.z))].push_back(a_idx);
			}

			// Squared distance from a_p to the nearest stored vertex, or a negative value when none is within
			// sqrt(a_maxSq). a_pos holds the positions of the indices passed to Add.
			[[nodiscard]] float NearestSq(const RE::NiPoint3& a_p, const std::vector<RE::NiPoint3>& a_pos, float a_maxSq) const
			{
				const std::int32_t cx = Cell(a_p.x);
				const std::int32_t cy = Cell(a_p.y);
				const std::int32_t cz = Cell(a_p.z);
				float              best = -1.0f;
				for (std::int32_t dx = -1; dx <= 1; ++dx) {
					for (std::int32_t dy = -1; dy <= 1; ++dy) {
						for (std::int32_t dz = -1; dz <= 1; ++dz) {
							const auto it = _cells.find(Key(cx + dx, cy + dy, cz + dz));
							if (it == _cells.end()) {
								continue;
							}
							for (const auto j : it->second) {
								const float d2 = (a_pos[j] - a_p).SqrLength();
								if (d2 <= a_maxSq && (best < 0.0f || d2 < best)) {
									best = d2;
								}
							}
						}
					}
				}
				return best;
			}

		private:
			[[nodiscard]] std::int32_t Cell(float a_v) const noexcept
			{
				return static_cast<std::int32_t>(std::floor(a_v * _invCell));
			}

			static std::uint64_t Key(std::int32_t a_x, std::int32_t a_y, std::int32_t a_z) noexcept
			{
				return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(a_x) & 0x1FFFFFu) << 42) |
				       (static_cast<std::uint64_t>(static_cast<std::uint32_t>(a_y) & 0x1FFFFFu) << 21) |
				       static_cast<std::uint64_t>(static_cast<std::uint32_t>(a_z) & 0x1FFFFFu);
			}

			float                                                         _invCell;
			std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> _cells;
		};

		std::vector<bool> FindDeeplyCoveredVertices(
			const std::vector<RE::NiPoint3>& a_pos,
			const std::vector<VertexCover>&  a_cover,
			float                            a_depth)
		{
			std::vector<bool> deep(a_pos.size(), false);
			if (a_depth < 0.01f) {
				for (std::size_t i = 0; i < a_pos.size(); ++i) {
					deep[i] = a_cover[i] == VertexCover::kCovered;
				}
				return deep;
			}

			VertexHashGrid openGrid(a_depth);
			for (std::uint32_t i = 0; i < a_pos.size(); ++i) {
				if (a_cover[i] == VertexCover::kOpen) {
					openGrid.Add(a_pos[i], i);
				}
			}

			const float depthSq = a_depth * a_depth;
			for (std::uint32_t i = 0; i < a_pos.size(); ++i) {
				if (a_cover[i] == VertexCover::kCovered) {
					deep[i] = openGrid.NearestSq(a_pos[i], a_pos, depthSq) < 0.0f;
				}
			}
			return deep;
		}

		// Per vertex, the share of its own skinning a locked SMP hair vertex keeps: 0 follows the head bone only
		// (covered by the helmet), 1 is untouched. Open hair within a_blendDist of covered hair ramps up smoothly,
		// so strands bend where they leave the helmet rim instead of tearing between locked and free vertices.
		std::vector<float> ComputeSmpLockKeepFactors(
			const std::vector<RE::NiPoint3>& a_pos,
			const std::vector<VertexCover>&  a_cover,
			float                            a_blendDist)
		{
			std::vector<float> keep(a_pos.size(), 1.0f);
			bool               anyCovered = false;
			for (std::size_t i = 0; i < a_pos.size(); ++i) {
				if (a_cover[i] == VertexCover::kCovered) {
					keep[i] = 0.0f;
					anyCovered = true;
				}
			}
			if (!anyCovered || a_blendDist < 0.01f) {
				return keep;
			}

			VertexHashGrid coveredGrid(a_blendDist);
			for (std::uint32_t i = 0; i < a_pos.size(); ++i) {
				if (a_cover[i] == VertexCover::kCovered) {
					coveredGrid.Add(a_pos[i], i);
				}
			}

			const float blendSq = a_blendDist * a_blendDist;
			for (std::uint32_t i = 0; i < a_pos.size(); ++i) {
				if (a_cover[i] != VertexCover::kOpen) {
					continue;
				}
				const float d2 = coveredGrid.NearestSq(a_pos[i], a_pos, blendSq);
				if (d2 >= 0.0f) {
					const float s = std::sqrt(d2) / a_blendDist;
					keep[i] = s * s * (3.0f - 2.0f * s);
				}
			}
			return keep;
		}

		// Vertex skinning data (VA_SKINNING): four half-float weights, then four byte bone indices.
		constexpr std::uint32_t kSkinningBytes = 12;

		// Checks that a_skinOff in this vertex data really holds skinning before it is rewritten: weights finite,
		// in [0, 1] and summing to about 1, and every weighted bone index inside the skin's bone list. Allows 1% odd
		// vertices so one stray weight does not disable the lock.
		bool LooksLikeSkinningData(
			const std::uint8_t* a_bytes,
			std::uint32_t       a_vertCount,
			std::uint32_t       a_stride,
			std::uint32_t       a_skinOff,
			std::uint32_t       a_boneCount) noexcept
		{
			if (!a_bytes || a_vertCount == 0 || a_skinOff + kSkinningBytes > a_stride) {
				return false;
			}
			std::uint32_t bad = 0;
			for (std::uint32_t v = 0; v < a_vertCount; ++v) {
				const auto*                  sp = a_bytes + static_cast<std::size_t>(v) * a_stride + a_skinOff;
				std::array<std::uint16_t, 4> halfW{};
				std::array<std::uint8_t, 4>  bone{};
				std::memcpy(halfW.data(), sp, sizeof(halfW));
				std::memcpy(bone.data(), sp + sizeof(halfW), sizeof(bone));

				float sum = 0.0f;
				bool  ok = true;
				for (std::size_t k = 0; k < 4 && ok; ++k) {
					const float w = HalfToFloat(halfW[k]);
					ok = std::isfinite(w) && w >= 0.0f && w <= 1.001f && (w == 0.0f || bone[k] < a_boneCount);
					sum += w;
				}
				if (!ok || std::fabs(sum - 1.0f) > 0.02f) {
					++bad;
				}
			}
			return static_cast<std::uint64_t>(bad) * 100u <= a_vertCount;
		}

		struct WeightLockCounts
		{
			std::uint32_t locked{ 0 };  // now follow the head bone only
			std::uint32_t eased{ 0 };   // partly locked, in the blend band below the rim
		};

		// Rewrites, in a copy of a hair vertex buffer, the skinning of each vertex with a_keep < 1 to
		// keep * (its own skinning) + (1 - keep) * (the head bone). Bone indices number the skin instance's bones.
		// When all four slots hold other bones, the weakest slot becomes the head and its bone's share goes there too.
		WeightLockCounts LockVertexWeightsToHead(
			std::uint8_t*             a_bytes,
			std::uint32_t             a_vertCount,
			std::uint32_t             a_stride,
			std::uint32_t             a_skinOff,
			std::uint8_t              a_headIdx,
			const std::vector<float>& a_keep) noexcept
		{
			WeightLockCounts    counts;
			const std::uint32_t n = (std::min)(a_vertCount, static_cast<std::uint32_t>(a_keep.size()));
			for (std::uint32_t v = 0; v < n; ++v) {
				const float keep = a_keep[v];
				if (!(keep < 0.999f)) {
					continue;
				}
				const float clampedKeep = (std::max)(keep, 0.0f);

				auto*                        sp = a_bytes + static_cast<std::size_t>(v) * a_stride + a_skinOff;
				std::array<std::uint16_t, 4> halfW{};
				std::array<std::uint8_t, 4>  bone{};
				std::memcpy(halfW.data(), sp, sizeof(halfW));
				std::memcpy(bone.data(), sp + sizeof(halfW), sizeof(bone));

				std::array<float, 4> w{};
				float                sum = 0.0f;
				bool                 valid = true;
				for (std::size_t k = 0; k < 4; ++k) {
					w[k] = HalfToFloat(halfW[k]);
					if (!std::isfinite(w[k]) || w[k] < 0.0f) {
						valid = false;
						break;
					}
					sum += w[k];
				}
				if (!valid || sum < 1e-3f) {
					continue;
				}

				std::size_t slot = 4;
				for (std::size_t k = 0; k < 4 && slot == 4; ++k) {
					if (bone[k] == a_headIdx && w[k] > 0.0f) {
						slot = k;
					}
				}
				for (std::size_t k = 0; k < 4 && slot == 4; ++k) {
					if (w[k] <= 0.0f) {
						slot = k;
					}
				}
				if (slot == 4) {
					slot = static_cast<std::size_t>(std::min_element(w.begin(), w.end()) - w.begin());
				}

				std::array<float, 4> newW{};
				for (std::size_t k = 0; k < 4; ++k) {
					newW[k] = clampedKeep * w[k];
				}
				newW[slot] += (1.0f - clampedKeep) * sum;

				std::array<std::uint16_t, 4> newHalfW{};
				std::array<std::uint8_t, 4>  newBone = bone;
				newBone[slot] = a_headIdx;
				for (std::size_t k = 0; k < 4; ++k) {
					newHalfW[k] = FloatToHalf(newW[k]);
				}
				if (newHalfW == halfW && newBone == bone) {
					continue;  // already follows the head bone only
				}
				std::memcpy(sp, newHalfW.data(), sizeof(newHalfW));
				std::memcpy(sp + sizeof(newHalfW), newBone.data(), sizeof(newBone));
				if (clampedKeep <= 0.0f) {
					++counts.locked;
				} else {
					++counts.eased;
				}
			}
			return counts;
		}

		// Cached fit results (see FitHasher). Every key starts from the solve's scene key, which covers the helmet,
		// circlet and head geometry in head space, the skull origins and every setting the stages read.
		struct SceneFitResult
		{
			CircletProfile      circletProfile;
			HelmetCoverGrid     coverGrid;
			AzimuthalRimProfile rimProfile;
			BrokenShellEdge     brokenEdge;
			OpeningEdge         openingEdge;
		};

		struct DynamicPushResult
		{
			std::vector<RE::NiPoint3> solvedRaw;   // skin-space positions to write
			std::vector<RE::NiPoint3> fittedHead;  // head-space fitted positions (empty unless needed)
			std::uint32_t             pushedVerts{ 0 };
			std::uint32_t             featheredVerts{ 0 };
			std::uint32_t             skullClampedVerts{ 0 };
			std::uint32_t             earOpeningVerts{ 0 };
			std::uint32_t             circletVerts{ 0 };
			std::uint32_t             maxPushIdx{ 0 };
			float                     maxPushDist{ 0.0f };
		};

		struct StaticPushResult
		{
			std::vector<std::uint8_t> deformedBytes;  // final vertex buffer contents, pushed and weight-locked
			std::vector<RE::NiPoint3> fittedHeadPos;
			std::uint32_t             pushedVerts{ 0 };
			std::uint32_t             featheredVerts{ 0 };
			std::uint32_t             skullClampedVerts{ 0 };
			std::uint32_t             earOpeningVerts{ 0 };
			std::uint32_t             circletVerts{ 0 };
			float                     maxPushDist{ 0.0f };
			WeightLockCounts          lockCounts;
		};

		struct SmpLockResult
		{
			std::vector<float> keep;
			std::uint32_t      coveredVerts{ 0 };
		};

		struct CoverCullResult
		{
			std::vector<bool>         hidden;
			std::vector<std::uint8_t> vertOutside;
			std::uint32_t             coveredVerts{ 0 };
			std::uint32_t             deepVerts{ 0 };
		};

		// Every stage but the scene stores one result per hair piece (the last one per index buffer), and one hairstyle
		// can have 8 or more distinct pieces. The limits must hold several helmets or actors, or switching between
		// them evicts results that are needed again soon and the pieces are solved anew. The two that keep whole vertex
		// arrays are limited by size as well, for very dense hair.
		constexpr std::size_t kMiB = 1024 * 1024;

		FitMemo<CutShell>                  g_cutShellMemo(16);
		FitMemo<SceneFitResult>            g_sceneFitMemo(16);
		FitMemo<DynamicPushResult>         g_dynamicPushMemo(96, 32 * kMiB);
		FitMemo<StaticPushResult>          g_staticPushMemo(64, 64 * kMiB);
		FitMemo<SmpLockResult>             g_smpLockMemo(96);
		FitMemo<CoverCullResult>           g_coverCullMemo(96);
		FitMemo<std::vector<std::uint8_t>> g_triOutsideMemo(192);

		void ClearFitMemos()
		{
			g_sceneFitMemo.Clear();
			g_dynamicPushMemo.Clear();
			g_staticPushMemo.Clear();
			g_smpLockMemo.Clear();
			g_coverCullMemo.Clear();
			g_triOutsideMemo.Clear();
			g_cutShellMemo.Clear();
			g_helmetBVHMemo.Clear();
			g_headBVHMemo.Clear();
		}

		// Open helmets only. The solver's push fits SMP hair in its rest pose, but physics bones then carry it far past
		// any push margin (wind, walking, turning), dragging covered strands out through the helmet. For each dynamic
		// SMP hair shape, this swaps in a copy of its vertex buffer in which covered vertices follow the head bone
		// only. Restored with the other VB swaps by RestoreActorStaticHairLocked. Static SMP hair is locked inside the
		// static solve, which already swaps its vertex buffer. Hair in a closed ear opening (a_closedOpenings) is locked
		// as well. Returns false when a locked buffer could not be swapped in.
		bool ApplyCoveredSmpHairLock(
			RE::FormID                                 a_actorID,
			const std::vector<RE::BSDynamicTriShape*>& a_dynamicHairShapes,
			const RE::NiPoint3&                        a_origin,
			const HelmetBVH&                           a_helmetBVH,
			const HelmetCoverGrid*                     a_closedOpenings,
			float                                      a_blendDist,
			std::uint64_t                              a_sceneKey,
			FitCacheStats&                             a_cacheStats,
			bool                                       a_debugLog)
		{
			if (a_helmetBVH.Empty()) {
				return true;
			}
			auto* device = RE::BSGraphics::Renderer::GetDevice();
			if (!device) {
				logs::warn("  [HairSolver:SmpLock] Renderer::GetDevice() returned null — skipping");
				return false;
			}
			bool complete = true;

			for (auto* shape : a_dynamicHairShapes) {
				if (!shape || IsCollisionProxyGeometry(shape) || !HasSmpPhysicsBones(shape)) {
					continue;
				}
				const std::string shapeName = SafeStr(shape->name.c_str());

				RE::NiTransform skinToHeadBone;
				std::uint32_t   headIdx = 0;
				if (!FindHeadBoneSkinToBone(shape, skinToHeadBone, &headIdx) || headIdx > 0xFFu) {
					continue;
				}

				std::vector<RE::NiPoint3> restPos;
				{
					std::scoped_lock lock(g_cacheMutex);
					if (auto actorIt = g_actorStates.find(a_actorID); actorIt != g_actorStates.end()) {
						if (auto it = actorIt->second.dynamicBackups.find(shape); it != actorIt->second.dynamicBackups.end()) {
							restPos = it->second.originalPositions;
						}
					}
				}
				if (restPos.empty()) {
					continue;
				}

				// Classified from the unpushed rest pose, like the covered-hair cull, so both agree on what the shell
				// covers (only the lock also counts closed ear openings).
				const std::uint64_t lockKey = FitHasher()
				                                  .Value(a_sceneKey)
				                                  .Value(std::uint32_t{ 0x4C4F434Bu })
				                                  .Value(skinToHeadBone)
				                                  .Vector(restPos)
				                                  .Finish();
				auto lockResult = g_smpLockMemo.Find(lockKey);
				a_cacheStats.Count(lockResult != nullptr);
				if (!lockResult) {
					SmpLockResult             computed;
					std::vector<RE::NiPoint3> headPos(restPos.size());
					std::vector<VertexCover>  cover(restPos.size(), VertexCover::kUnknown);
					for (std::size_t v = 0; v < restPos.size(); ++v) {
						headPos[v] = skinToHeadBone * restPos[v];
						if (std::isfinite(headPos[v].x) && std::isfinite(headPos[v].y) && std::isfinite(headPos[v].z)) {
							cover[v] = ClassifyHeadgearCover(headPos[v], a_origin, a_helmetBVH, a_closedOpenings);
							if (cover[v] == VertexCover::kCovered) {
								++computed.coveredVerts;
							}
						}
					}
					if (computed.coveredVerts > 0) {
						computed.keep = ComputeSmpLockKeepFactors(headPos, cover, a_blendDist);
					}
					lockResult = g_smpLockMemo.Insert(lockKey, std::move(computed));
				}
				const std::uint32_t       coveredVerts = lockResult->coveredVerts;
				if (coveredVerts == 0) {
					continue;
				}
				const std::vector<float>& keep = lockResult->keep;

				const auto* skinInst = shape->GetGeometryRuntimeData().skinInstance.get();
				const auto* skinData = skinInst ? skinInst->skinData.get() : nullptr;
				const auto* skinPart = skinInst ? skinInst->skinPartition.get() : nullptr;
				if (!skinData || !skinPart || !skinPart->partitions.data() || skinPart->numPartitions == 0) {
					complete = false;
					continue;
				}
				const std::uint32_t vertCount = skinPart->vertexCount;
				if (vertCount != restPos.size()) {
					if (a_debugLog) {
						logs::info(
							"  [HairSolver:SmpLock] '{}' skipped: skin partition has {} verts but dynamic data has {}",
							shapeName,
							vertCount,
							restPos.size());
					}
					continue;
				}

				// Partitions normally share one vertex buffer; group them by buffer so each is copied once.
				std::vector<std::pair<REX::W32::ID3D11Buffer*, std::vector<RE::BSGraphics::TriShape*>>> vbGroups;
				{
					std::scoped_lock    lock(g_cacheMutex);
					const auto*         parts = skinPart->partitions.data();
					const std::uint32_t numParts = (std::min)(skinPart->numPartitions, 256u);
					for (std::uint32_t p = 0; p < numParts; ++p) {
						auto* td = parts[p].buffData;
						if (!td || !td->vertexBuffer) {
							continue;
						}
						if (auto vbIt = g_patchedStaticVBToActor.find(td);
						    vbIt != g_patchedStaticVBToActor.end() && vbIt->second != a_actorID) {
							continue;
						}
						auto groupIt = std::find_if(vbGroups.begin(), vbGroups.end(), [td](const auto& a_group) {
							return a_group.first == td->vertexBuffer;
						});
						if (groupIt == vbGroups.end()) {
							vbGroups.push_back({ td->vertexBuffer, { td } });
						} else if (std::find(groupIt->second.begin(), groupIt->second.end(), td) == groupIt->second.end()) {
							groupIt->second.push_back(td);
						}
					}
				}

				if (vbGroups.empty()) {
					complete = false;  // no partition has its vertex buffer yet
				}
				WeightLockCounts counts;
				std::uint32_t    swappedVBs = 0;
				for (auto& [origVB, triShapes] : vbGroups) {
					const auto srcIt = std::find_if(triShapes.begin(), triShapes.end(), [](const RE::BSGraphics::TriShape* a_td) {
						return a_td->rawVertexData != nullptr;
					});
					if (srcIt == triShapes.end()) {
						if (a_debugLog) {
							logs::info("  [HairSolver:SmpLock] '{}' skipped a VB: no rawVertexData", shapeName);
						}
						complete = false;
						continue;
					}
					auto* srcTD = *srcIt;

					REX::W32::D3D11_BUFFER_DESC origDesc{};
					origVB->GetDesc(&origDesc);
					const std::uint32_t vbBytes = origDesc.byteWidth;
					auto                vdesc = srcTD->vertexDesc;
					const std::uint32_t stride = vdesc.GetSize();
					const std::uint32_t skinOff = vdesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_SKINNING);
					if (!vdesc.HasFlag(RE::BSGraphics::Vertex::VF_SKINNED) || stride == 0 ||
					    static_cast<std::uint64_t>(stride) * vertCount != vbBytes ||
					    !LooksLikeSkinningData(srcTD->rawVertexData, vertCount, stride, skinOff, skinData->GetBoneCount())) {
						if (a_debugLog) {
							logs::info(
								"  [HairSolver:SmpLock] '{}' skipped a VB: unexpected layout (skinned={} stride={} skinOff={} vbBytes={} verts={})",
								shapeName,
								vdesc.HasFlag(RE::BSGraphics::Vertex::VF_SKINNED),
								stride,
								skinOff,
								vbBytes,
								vertCount);
						}
						continue;
					}

					std::vector<std::uint8_t> lockedBytes(srcTD->rawVertexData, srcTD->rawVertexData + vbBytes);
					const WeightLockCounts    vbCounts = LockVertexWeightsToHead(
						lockedBytes.data(),
						vertCount,
						stride,
						skinOff,
						static_cast<std::uint8_t>(headIdx),
						keep);
					if (vbCounts.locked + vbCounts.eased == 0) {
						continue;
					}

					REX::W32::D3D11_BUFFER_DESC newDesc{};
					newDesc.byteWidth = vbBytes;
					newDesc.usage = REX::W32::D3D11_USAGE_DEFAULT;
					newDesc.bindFlags = REX::W32::D3D11_BIND_VERTEX_BUFFER;
					newDesc.cpuAccessFlags = 0;
					newDesc.miscFlags = 0;
					newDesc.structureByteStride = origDesc.structureByteStride;

					REX::W32::D3D11_SUBRESOURCE_DATA initData{};
					initData.sysMem = lockedBytes.data();

					REX::W32::ID3D11Buffer* lockedVB = nullptr;
					const auto               hr = device->CreateBuffer(&newDesc, &initData, &lockedVB);
					if (hr < 0 || !lockedVB) {
						logs::warn(
							"  [HairSolver:SmpLock] CreateBuffer failed for '{}' (hr=0x{:08X}, bytes={})",
							shapeName,
							static_cast<std::uint32_t>(hr),
							vbBytes);
						complete = false;
						continue;
					}

					{
						std::scoped_lock lock(g_cacheMutex);

						// The backup's own references: origVB gets one here, lockedVB keeps the one CreateBuffer gave.
						origVB->AddRef();

						StaticHairVBBackup backup;
						backup.shapeName = shapeName;
						backup.shapeRef.reset(shape);
						backup.partitionRef.reset(const_cast<RE::NiSkinPartition*>(skinPart));
						backup.origVB = origVB;
						backup.deformedVB = lockedVB;

						for (auto* td : triShapes) {
							if (td && td->vertexBuffer == origVB) {
								// Move this slot's reference from origVB to lockedVB (see the ownership note at StaticHairVBBackup).
								lockedVB->AddRef();
								td->vertexBuffer = lockedVB;
								origVB->Release();
								backup.patchedTriShapes.push_back(td);
								g_patchedStaticVBToActor[td] = a_actorID;
							}
						}

						g_actorStates[a_actorID].staticBackups.push_back(std::move(backup));
					}

					counts = vbCounts;
					++swappedVBs;
				}

				if (a_debugLog) {
					logs::info(
						"  [HairSolver:SmpLock] '{}': locked {}/{} verts to the head, eased {} below the rim (blend={:.2f}) | coveredVerts={} | swappedVBs={}",
						shapeName,
						counts.locked,
						vertCount,
						counts.eased,
						a_blendDist,
						coveredVerts,
						swappedVBs);
				}
			}
			return complete;
		}

		// Builds a culled copy of each hair TriShape's index buffer and swaps it in (restored by RestoreActorIBsLocked).
		// kHoodCut culls a triangle when any vertex is past the hood cut planes. kOpenHelmet culls a triangle when its
		// fitted hair reaches outside the helmet shell (hideOutsideShell), or, for SMP hair with cullDeepCoveredSmp,
		// when all three vertices are deeply covered, so triangles crossing the helmet rim stay drawn. Returns false when
		// a culled buffer could not be swapped in.
		bool ApplyHairIndexBufferTrim(
			RE::FormID                                 a_actorID,
			const std::vector<RE::BSDynamicTriShape*>& a_dynamicHairShapes,
			const std::vector<RE::BSGeometry*>&        a_staticHairGeoms,
			const HairTrimParams&                      a_params,
			bool                                       a_debugLog)
		{
			const bool  coveredMode = a_params.mode == HairTrimMode::kOpenHelmet;
			const char* tag = coveredMode ? "[HairSolver:CoverCull]" : "[HairSolver:HoodTrim]";
			const bool  hasPinned = a_params.pinned && !a_params.pinned->empty();
			if (coveredMode && !hasPinned && (!a_params.helmetBVH || a_params.helmetBVH->Empty())) {
				return true;
			}

			auto* device = RE::BSGraphics::Renderer::GetDevice();
			if (!device) {
				logs::warn("  {} Renderer::GetDevice() returned null — skipping IB trim", tag);
				return false;
			}
			bool complete = true;

			const RE::NiPoint3& origin = a_params.origin;
			const float         cutBottomZ = origin.z + Settings::GetHoodCutBottomOffsetZ();
			const float         cutBackY = origin.y + Settings::GetHoodCutBackOffsetY();
			const float         cutBackZ = origin.z + Settings::GetHoodCutBackOffsetZ();
			const float         cutFarBackY = origin.y + Settings::GetHoodCutFarBackOffsetY();

			std::vector<RE::BSGeometry*> geoms;
			geoms.reserve(a_dynamicHairShapes.size() + a_staticHairGeoms.size());
			std::unordered_set<const RE::BSGeometry*> seenGeoms;
			for (auto* s : a_dynamicHairShapes) {
				if (s && !IsCollisionProxyGeometry(s) && seenGeoms.insert(s).second) {
					geoms.push_back(s);
				}
			}
			for (auto* g : a_staticHairGeoms) {
				if (g && !IsCollisionProxyGeometry(g) && seenGeoms.insert(g).second) {
					geoms.push_back(g);
				}
			}

			struct IBTarget
			{
				RE::BSGraphics::TriShape* td{ nullptr };
				const RE::NiSkinPartition* partition{ nullptr };  // owner of td, or null for rendererData
				const std::uint16_t*      triList{ nullptr };
				const std::uint16_t*      vertexMap{ nullptr };
				std::uint16_t             partVerts{ 0 };
				std::uint16_t             partTris{ 0 };
			};

			std::unordered_set<const RE::BSGraphics::TriShape*> seenTriShapes;
			std::uint32_t                                       totalCulledAll = 0;
			std::uint32_t                                       totalTrisAll = 0;
			std::uint32_t                                       swappedIBsAll = 0;

			for (auto* geom : geoms) {
				// The deep-cover cull is for SMP hair only: it moves relative to the head, while pushed non-SMP hair
				// stays put under the helmet. Hair reaching outside the shell is hidden whatever kind it is.
				const bool deepCull = coveredMode && a_params.cullDeepCoveredSmp && HasSmpPhysicsBones(geom);
				const bool outsideCull = coveredMode && a_params.hideOutsideShell && a_params.fittedHeadPos && a_params.headBVH && a_params.brokenEdge;
				const std::vector<std::uint32_t>* pinned = nullptr;
				if (hasPinned) {
					if (const auto it = a_params.pinned->find(geom); it != a_params.pinned->end()) {
						pinned = &it->second;
					}
				}
				if (coveredMode && !deepCull && !outsideCull && !pinned) {
					continue;
				}

				RE::NiTransform skinToHeadBone;
				if (!FindHeadBoneSkinToBone(geom, skinToHeadBone)) {
					continue;
				}

				const std::string shapeName = SafeStr(geom->name.c_str());
				const auto&       geomData = geom->GetGeometryRuntimeData();
				const auto*       skinInst = geomData.skinInstance.get();
				const auto*       skinPart = skinInst ? skinInst->skinPartition.get() : nullptr;

				std::vector<IBTarget> targets;
				std::unordered_set<const RE::BSGraphics::TriShape*> geomSeenTD;

				if (skinPart && skinPart->partitions.data() && skinPart->numPartitions > 0) {
					const auto*         parts = skinPart->partitions.data();
					const std::uint32_t numParts = (std::min)(skinPart->numPartitions, 256u);
					for (std::uint32_t p = 0; p < numParts; ++p) {
						const auto& part = parts[p];
						auto*       td = part.buffData;
						if (td && td->indexBuffer && geomSeenTD.insert(td).second && seenTriShapes.insert(td).second) {
							targets.push_back({ td, skinPart, part.triList, part.vertexMap, part.vertices, part.triangles });
						}
					}
				}

				if (auto* rd = geomData.rendererData;
				    rd && rd->indexBuffer && geomSeenTD.insert(rd).second && seenTriShapes.insert(rd).second) {
					targets.push_back({ rd, nullptr, nullptr, nullptr, 0, 0 });
				}

				if (targets.empty()) {
					complete = false;  // no index buffer yet
					continue;
				}

				// Rest-pose vertex positions in head-bone space; validPos[v] is false where the position was unreadable.
				std::vector<RE::NiPoint3> headPos;
				std::vector<bool>         validPos;
				if (auto* dyn = geom->AsDynamicTriShape()) {
					std::vector<RE::NiPoint3> origPos;
					{
						std::scoped_lock lock(g_cacheMutex);
						if (auto actorIt = g_actorStates.find(a_actorID); actorIt != g_actorStates.end()) {
							if (auto it = actorIt->second.dynamicBackups.find(dyn); it != actorIt->second.dynamicBackups.end()) {
								origPos = it->second.originalPositions;
							}
						}
					}
					headPos.resize(origPos.size());
					validPos.assign(origPos.size(), true);
					for (std::size_t v = 0; v < origPos.size(); ++v) {
						headPos[v] = skinToHeadBone * origPos[v];
					}
				} else {
					for (const auto& t : targets) {
						auto* td = t.td;
						if (!td || !td->rawVertexData) {
							continue;
						}
						auto          vdesc = td->vertexDesc;
						std::uint32_t actualStride = vdesc.GetSize();
						std::uint32_t vbBytes = 0;
						if (td->vertexBuffer) {
							REX::W32::D3D11_BUFFER_DESC vbDesc{};
							reinterpret_cast<REX::W32::ID3D11Buffer*>(td->vertexBuffer)->GetDesc(&vbDesc);
							vbBytes = vbDesc.byteWidth;
						}
						std::uint32_t vertCount = skinPart ? skinPart->vertexCount : 0u;
						if (vertCount == 0) {
							vertCount = t.partVerts;
						}
						if (vertCount > 0 && vbBytes > 0 && (vbBytes % vertCount) == 0) {
							actualStride = vbBytes / vertCount;
						} else if (actualStride > 0 && vbBytes > 0 && (vbBytes % actualStride) == 0) {
							vertCount = vbBytes / actualStride;
						}
						if (vertCount == 0 || actualStride < 6) {
							continue;
						}

						const std::uint32_t posOff = vdesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_POSITION);
						const std::uint32_t posByteWidth = ComputePositionByteWidth(vdesc, actualStride);
						const bool          isFloatPos =
							vdesc.HasFlag(RE::BSGraphics::Vertex::VF_FULLPREC) ||
							vdesc.HasFlag(RE::BSGraphics::Vertex::VF_SKINNED) ||
							posByteWidth >= 12;

						if ((isFloatPos && posOff + 12 > actualStride) || (!isFloatPos && posOff + 6 > actualStride)) {
							continue;
						}

						headPos.assign(vertCount, RE::NiPoint3());
						validPos.assign(vertCount, false);
						const auto* vtxBase = td->rawVertexData;
						for (std::uint32_t v = 0; v < vertCount; ++v) {
							const auto* vp = vtxBase + static_cast<std::size_t>(v) * actualStride + posOff;
							float       x = 0.0f, y = 0.0f, z = 0.0f;
							if (isFloatPos) {
								std::memcpy(&x, vp + 0, sizeof(float));
								std::memcpy(&y, vp + 4, sizeof(float));
								std::memcpy(&z, vp + 8, sizeof(float));
							} else {
								std::uint16_t hx = 0, hy = 0, hz = 0;
								std::memcpy(&hx, vp + 0, sizeof(std::uint16_t));
								std::memcpy(&hy, vp + 2, sizeof(std::uint16_t));
								std::memcpy(&hz, vp + 4, sizeof(std::uint16_t));
								x = HalfToFloat(hx);
								y = HalfToFloat(hy);
								z = HalfToFloat(hz);
							}
							if (std::isfinite(x) && std::isfinite(y) && std::isfinite(z)) {
								headPos[v] = skinToHeadBone * RE::NiPoint3(x, y, z);
								validPos[v] = true;
							}
						}
						break;
					}
				}

				if (headPos.empty()) {
					complete = false;  // no readable vertex data yet
					continue;
				}

				// Fitted positions for the outside-shell test, when the solve recorded them for this geometry.
				const std::vector<RE::NiPoint3>* fitted = nullptr;
				if (outsideCull) {
					if (auto it = a_params.fittedHeadPos->find(geom);
					    it != a_params.fittedHeadPos->end() && it->second.size() == headPos.size()) {
						fitted = &it->second;
					}
				}
				if (coveredMode && !deepCull && !fitted && !pinned) {
					continue;
				}

				// Open-helmet cover tests are cached by content (see FitHasher); the hood cut is cheap and is not.
				const bool          useCache = coveredMode && a_params.sceneKey != 0;
				std::uint64_t       cullKey = 0;
				std::shared_ptr<const CoverCullResult> cullResult;
				if (useCache) {
					FitHasher hasher;
					hasher.Value(a_params.sceneKey)
						.Value(std::uint32_t{ 0x43554C4Cu })
						.Value(deepCull)
						.Value(fitted != nullptr)
						.Value(a_params.keepHairInOpenings)
						.Vector(headPos)
						.Bools(validPos);
					if (fitted) {
						hasher.Vector(*fitted);
					}
					cullKey = hasher.Finish();
					cullResult = g_coverCullMemo.Find(cullKey);
					if (a_params.cacheStats) {
						a_params.cacheStats->Count(cullResult != nullptr);
					}
				}
				if (!cullResult) {
					CoverCullResult computed;
					computed.hidden.assign(headPos.size(), false);
					if (fitted) {
						computed.vertOutside = FindVerticesOutsideShell(*fitted, validPos, origin, *a_params.helmetBVH, *a_params.headBVH, *a_params.brokenEdge);
					}
					if (deepCull) {
						std::vector<VertexCover> cover(headPos.size(), VertexCover::kUnknown);
						for (std::size_t v = 0; v < headPos.size(); ++v) {
							if (validPos[v]) {
								cover[v] = ClassifyHeadgearCover(headPos[v], origin, *a_params.helmetBVH);
								if (cover[v] == VertexCover::kCovered) {
									++computed.coveredVerts;
								}
							}
						}
						computed.hidden = FindDeeplyCoveredVertices(headPos, cover, a_params.coveredCullDepth);
						computed.deepVerts = static_cast<std::uint32_t>(std::count(computed.hidden.begin(), computed.hidden.end(), true));
					}
					cullResult = useCache ? g_coverCullMemo.Insert(cullKey, std::move(computed)) :
					                        std::make_shared<const CoverCullResult>(std::move(computed));
				}
				const std::vector<std::uint8_t>& vertOutside = cullResult->vertOutside;

				std::vector<bool> hidden = cullResult->hidden;
				std::uint32_t     coveredVerts = cullResult->coveredVerts;
				std::uint32_t     deepVerts = cullResult->deepVerts;
				std::uint32_t     outsideTris = 0;
				if (!coveredMode) {
					for (std::size_t v = 0; v < headPos.size(); ++v) {
						if (validPos[v]) {
							const RE::NiPoint3& V = headPos[v];
							hidden[v] = (V.z < cutBottomZ) ||
							            (V.y < cutBackY && V.z < cutBackZ) ||
							            (V.y < cutFarBackY);
						}
					}
				}

				std::uint32_t geomCulledTris = 0;
				std::uint32_t geomTotalTris = 0;
				std::uint32_t geomSwappedIBs = 0;

				for (const auto& target : targets) {
					auto* td = target.td;
					auto* origIB = td->indexBuffer;
					if (!origIB) {
						continue;
					}
					{
						std::scoped_lock lock(g_cacheMutex);
						if (auto ibIt = g_patchedIBToActor.find(td);
						    ibIt != g_patchedIBToActor.end() && ibIt->second != a_actorID) {
							continue;
						}
					}

					REX::W32::D3D11_BUFFER_DESC origDesc{};
					origIB->GetDesc(&origDesc);
					const std::uint32_t ibBytes = origDesc.byteWidth;
					if (ibBytes < 6 || (ibBytes % sizeof(std::uint16_t)) != 0) {
						continue;
					}

					const std::uint32_t totalIdxCount = ibBytes / sizeof(std::uint16_t);
					const std::uint32_t triCount = totalIdxCount / 3u;
					if (triCount == 0) {
						continue;
					}

					// The replacement IB is read by the GPU against the whole shape's vertex buffer, so it must hold
					// shape-global indices. triList is partition-local; BuildGlobalPartitionIndices maps it through
					// vertexMap and rejects anything out of range, in which case this IB is left untouched.
					const std::uint16_t* triList =
						(target.triList && static_cast<std::uint32_t>(target.partTris) * 3u >= totalIdxCount) ? target.triList : nullptr;
					std::vector<std::uint16_t> newIndices = BuildGlobalPartitionIndices(
						td->rawIndexData,
						triList,
						target.vertexMap,
						target.partVerts,
						totalIdxCount,
						static_cast<std::uint32_t>(hidden.size()));
					if (newIndices.size() != totalIdxCount) {
						if (a_debugLog) {
							logs::info(
								"  {} '{}' skipped IB (rawIndexData={}, triList={}, partVerts={}, partTris={}, idxCount={}, verts={}): no safe shape-global indices",
								tag,
								shapeName,
								td->rawIndexData != nullptr,
								target.triList != nullptr,
								target.partVerts,
								target.partTris,
								totalIdxCount,
								hidden.size());
						}
						continue;
					}

					std::shared_ptr<const std::vector<std::uint8_t>> triOutsidePtr;
					if (fitted) {
						const std::uint64_t triKey = useCache ? FitHasher().Value(cullKey).Vector(newIndices).Finish() : 0;
						if (useCache) {
							triOutsidePtr = g_triOutsideMemo.Find(triKey);
							if (a_params.cacheStats) {
								a_params.cacheStats->Count(triOutsidePtr != nullptr);
							}
						}
						if (!triOutsidePtr) {
							auto computed = FindTrianglesOutsideShell(newIndices, *fitted, validPos, vertOutside, origin, *a_params.helmetBVH, *a_params.headBVH, *a_params.brokenEdge, a_params.keepHairInOpenings);
							triOutsidePtr = useCache ? g_triOutsideMemo.Insert(triKey, std::move(computed)) :
							                           std::make_shared<const std::vector<std::uint8_t>>(std::move(computed));
						}
					}
					static const std::vector<std::uint8_t> kNoTriOutside;
					const std::vector<std::uint8_t>&       triOutside = triOutsidePtr ? *triOutsidePtr : kNoTriOutside;

					std::uint32_t culledTris = 0;
					for (std::uint32_t t = 0; t < triCount; ++t) {
						const std::uint16_t i0 = newIndices[t * 3 + 0];
						const std::uint16_t i1 = newIndices[t * 3 + 1];
						const std::uint16_t i2 = newIndices[t * 3 + 2];

						const bool h0 = i0 < hidden.size() && hidden[i0];
						const bool h1 = i1 < hidden.size() && hidden[i1];
						const bool h2 = i2 < hidden.size() && hidden[i2];
						const bool outside = t < triOutside.size() && triOutside[t] != 0;
						if (outside) {
							++outsideTris;
						}
						const bool touchesPinned = pinned && std::any_of(pinned->begin(), pinned->end(), [&](std::uint32_t a_v) {
							return i0 == a_v || i1 == a_v || i2 == a_v;
						});
						if (touchesPinned || (coveredMode ? (outside || (h0 && h1 && h2)) : (h0 || h1 || h2))) {
							newIndices[t * 3 + 0] = 0;
							newIndices[t * 3 + 1] = 0;
							newIndices[t * 3 + 2] = 0;
							++culledTris;
						}
					}

					geomTotalTris += triCount;
					geomCulledTris += culledTris;

					if (culledTris == 0) {
						continue;
					}

					REX::W32::D3D11_BUFFER_DESC newDesc{};
					newDesc.byteWidth = ibBytes;
					newDesc.usage = REX::W32::D3D11_USAGE_DEFAULT;
					newDesc.bindFlags = REX::W32::D3D11_BIND_INDEX_BUFFER;
					newDesc.cpuAccessFlags = 0;
					newDesc.miscFlags = 0;
					newDesc.structureByteStride = origDesc.structureByteStride;

					REX::W32::D3D11_SUBRESOURCE_DATA initData{};
					initData.sysMem = newIndices.data();
					initData.sysMemPitch = 0;
					initData.sysMemSlicePitch = 0;

					REX::W32::ID3D11Buffer* culledIB = nullptr;
					const auto               hr = device->CreateBuffer(&newDesc, &initData, &culledIB);
					if (hr < 0 || !culledIB) {
						logs::warn(
							"  {} CreateBuffer failed for '{}' (hr=0x{:08X}, bytes={})",
							tag,
							shapeName,
							static_cast<std::uint32_t>(hr),
							ibBytes);
						complete = false;
						continue;
					}

					{
						std::scoped_lock lock(g_cacheMutex);

						// The backup's own references: origIB gets one here, culledIB keeps the one CreateBuffer gave.
						origIB->AddRef();

						HairIBBackup ibBackup;
						ibBackup.shapeName = shapeName;
						ibBackup.shapeRef.reset(geom);
						ibBackup.partitionRef.reset(const_cast<RE::NiSkinPartition*>(target.partition));
						ibBackup.origIB = origIB;
						ibBackup.culledIB = culledIB;
						ibBackup.triShape = td;

						if (td->indexBuffer == origIB) {
							// Move the slot's reference from origIB to culledIB (see the ownership note at HairIBBackup).
							culledIB->AddRef();
							td->indexBuffer = culledIB;
							origIB->Release();
							ibBackup.swapped = true;
							g_patchedIBToActor[td] = a_actorID;
						}

						g_actorStates[a_actorID].ibBackups.push_back(std::move(ibBackup));
					}

					++geomSwappedIBs;
				}

				totalTrisAll += geomTotalTris;
				totalCulledAll += geomCulledTris;
				swappedIBsAll += geomSwappedIBs;

				if (a_debugLog && geomTotalTris > 0) {
					if (coveredMode) {
						logs::info(
							"  {} '{}': culled {}/{} tris | outsideShell={} (test={}) | deepCover={} coveredVerts={}/{} deepVerts={} (depth={:.2f}) | swappedIBs={}",
							tag,
							shapeName,
							geomCulledTris,
							geomTotalTris,
							outsideTris,
							fitted != nullptr,
							deepCull,
							coveredVerts,
							headPos.size(),
							deepVerts,
							a_params.coveredCullDepth,
							geomSwappedIBs);
					} else {
						logs::info(
							"  {} '{}': culled {}/{} tris | swappedIBs={}",
							tag,
							shapeName,
							geomCulledTris,
							geomTotalTris,
							geomSwappedIBs);
					}
				}
			}

			if (a_debugLog) {
				if (coveredMode) {
					logs::info(
						"  {} Summary: culled {}/{} tris across {} swapped IB(s)",
						tag,
						totalCulledAll,
						totalTrisAll,
						swappedIBsAll);
				} else {
					logs::info(
						"  {} Summary: culled {}/{} tris across {} swapped IB(s) (cutBottomZ={:.2f}, cutBackY={:.2f}, cutBackZ={:.2f}, cutFarBackY={:.2f})",
						tag,
						totalCulledAll,
						totalTrisAll,
						swappedIBsAll,
						cutBottomZ,
						cutBackY,
						cutBackZ,
						cutFarBackY);
				}
			}
			return complete;
		}

		// Hair Positioner moves the player's hair by rewriting the same buffers we fit (see HairBaseTracking.h).
		bool IsHairPositionerLoaded()
		{
			static const bool loaded = REX::W32::GetModuleHandleW(L"HairPositioner.dll") != nullptr;
			return loaded;
		}

		// Checks whether another mod rewrote the shape's buffer since our fit went in, and updates the backup when it
		// moved the hair.
		HairBase::BufferContents InspectDynamicBufferLocked(HairBackup& a_backup, RE::BSDynamicTriShape* a_shape)
		{
			const std::size_t count = a_backup.vertexCount;
			if (!a_shape || count == 0 || a_backup.deformedVec4.size() != count || a_backup.originalPositions.size() != count) {
				return HairBase::BufferContents::kOurFit;
			}

			std::vector<RE::NiPoint3> current(count);
			auto&                     dynData = a_shape->GetDynamicTrishapeRuntimeData();
			{
				RE::BSSpinLockGuard locker(dynData.lock);
				if (!dynData.dynamicData || dynData.dynamicData != a_backup.dynamicDataPtr ||
				    a_shape->GetTrishapeRuntimeData().vertexCount != count || dynData.dataSize < count * 16u) {
					return HairBase::BufferContents::kOurFit;
				}
				const auto* floats = static_cast<const float*>(dynData.dynamicData);
				for (std::size_t i = 0; i < count; ++i) {
					current[i] = RE::NiPoint3(floats[i * 4 + 0], floats[i * 4 + 1], floats[i * 4 + 2]);
				}
			}
			std::vector<RE::NiPoint3> fitted(count);
			for (std::size_t i = 0; i < count; ++i) {
				fitted[i] = RE::NiPoint3(a_backup.deformedVec4[i][0], a_backup.deformedVec4[i][1], a_backup.deformedVec4[i][2]);
			}

			const bool tookFitBefore = a_backup.takenFit.Active();
			const auto contents = HairBase::InspectBuffer(
				current,
				fitted,
				a_backup.hadMorphBase,
				a_backup.originalPositions,
				a_backup.takenFit);
			if (contents == HairBase::BufferContents::kNewOriginal) {
				a_backup.originalChanged = true;
				if (Settings::IsDebugLogging()) {
					logs::info(
						"  [HairSolver] '{}' was moved by another mod{} — fitting it again from there",
						a_backup.shapeName,
						a_backup.takenFit.Active() ? (tookFitBefore ? ", still starting from the fitted hair" : ", starting from the fitted hair") : "");
				}
			}
			return contents;
		}

		HairBackup* EnsureBackupLocked(
			ActorSolverState&      a_state,
			RE::BSDynamicTriShape* a_shape,
			bool&                  a_outNewlyCached)
		{
			a_outNewlyCached = false;
			if (!a_shape) {
				return nullptr;
			}

			const auto        vertCount = a_shape->GetTrishapeRuntimeData().vertexCount;
			auto&             dynData = a_shape->GetDynamicTrishapeRuntimeData();
			const std::string name = SafeStr(a_shape->name.c_str());

			if (vertCount == 0) {
				return nullptr;
			}

			auto it = a_state.dynamicBackups.find(a_shape);
			if (it != a_state.dynamicBackups.end()) {
				bool reusable = false;
				{
					RE::BSSpinLockGuard locker(dynData.lock);
					reusable = it->second.vertexCount == vertCount &&
					           it->second.dynamicDataPtr == dynData.dynamicData &&
					           it->second.shapeName == name;
				}
				if (reusable) {
					it->second.shapeRef.reset(a_shape);
					// Another mod may have moved the hair since the last fit: solve from where it is now.
					InspectDynamicBufferLocked(it->second, a_shape);
					return std::addressof(it->second);
				}
			}

			HairBackup backup;
			backup.shapeName = name;
			backup.shapeRef.reset(a_shape);
			backup.vertexCount = vertCount;
			backup.hadMorphBase = FindFaceGenBasePositions(a_shape, vertCount) != nullptr;

			bool captured = false;
			{
				RE::BSSpinLockGuard locker(dynData.lock);
				if (dynData.dynamicData &&
				    dynData.dataSize >= static_cast<std::uint32_t>(vertCount) * 16u &&
				    (dynData.dataSize / vertCount) == 16u) {
					backup.dynamicDataPtr = dynData.dynamicData;
					backup.originalPositions.resize(vertCount);
					backup.originalW.resize(vertCount);
					const auto* floats = static_cast<const float*>(dynData.dynamicData);
					for (std::uint16_t i = 0; i < vertCount; ++i) {
						backup.originalPositions[i] = RE::NiPoint3(
							floats[i * 4 + 0],
							floats[i * 4 + 1],
							floats[i * 4 + 2]);
						backup.originalW[i] = floats[i * 4 + 3];
					}
					captured = true;
				}
			}

			if (!captured) {
				return nullptr;
			}

			auto [insertedIt, _] = a_state.dynamicBackups.insert_or_assign(a_shape, std::move(backup));
			a_outNewlyCached = true;
			return std::addressof(insertedIt->second);
		}

		REL::Relocation<void (*)(RE::BSFaceGenNiNode*, RE::NiCullingProcess&, std::int32_t)> g_origFaceGenOnVisible;
		REL::Relocation<void (*)(RE::PlayerCharacter*, float)>                              g_origPlayerUpdate;
		REL::Relocation<void (*)(RE::PlayerCharacter*, bool)>                               g_origPlayerOnItemEquipped;
		REL::Relocation<void (*)(RE::Character*, RE::NiAVObject*, bool)>                    g_origCharacterSet3D;
		REL::Relocation<void (*)(RE::Character*, bool)>                                     g_origCharacterOnItemEquipped;

		void Hook_FaceGenOnVisible(RE::BSFaceGenNiNode* a_this, RE::NiCullingProcess& a_process, std::int32_t a_alphaGroupIndex)
		{
			const auto activeCount = g_activeDeformationCount.load(std::memory_order_acquire);
			if (a_this && activeCount > 0) {
				if (activeCount != 1 || a_this == g_singleActiveFaceNode.load(std::memory_order_acquire)) {
					ReapplyIfOverwritten("BSFaceGenNiNode::OnVisible", a_this, false);
				}
			}

			if (a_this && HeadgearInspector::IsSmpProbeActive()) {
				HeadgearInspector::OnFaceGenOnVisibleForProbe(a_this);
			}

			g_origFaceGenOnVisible(a_this, a_process, a_alphaGroupIndex);
		}

		void Hook_PlayerUpdate(RE::PlayerCharacter* a_this, float a_delta)
		{
			g_origPlayerUpdate(a_this, a_delta);
			NoteMainThread();

			if (a_this) {
				HeadgearInspector::OnPlayerUpdateTick(a_this);
			}
		}

		void Hook_PlayerOnItemEquipped(RE::PlayerCharacter* a_this, bool a_playAnim)
		{
			g_origPlayerOnItemEquipped(a_this, a_playAnim);

			if (a_this && Settings::IsEnabled()) {
				HeadgearInspector::OnPlayerItemEquippedSync(a_this);
			}
		}

		void Hook_CharacterSet3D(RE::Character* a_this, RE::NiAVObject* a_object, bool a_queue3DTasks)
		{
			if (a_this && a_object == nullptr && !a_this->IsPlayerRef()) {
				HeadgearInspector::OnActor3DDetaching(a_this->GetFormID());
			}

			g_origCharacterSet3D(a_this, a_object, a_queue3DTasks);

			if (a_this && a_object != nullptr && !a_this->IsPlayerRef() &&
			    Settings::IsEnabled() && Settings::IsEnableNPCs()) {
				HeadgearInspector::OnNPC3DAttached(a_this);
			}
		}

		void Hook_CharacterOnItemEquipped(RE::Character* a_this, bool a_playAnim)
		{
			g_origCharacterOnItemEquipped(a_this, a_playAnim);

			if (a_this && !a_this->IsPlayerRef() &&
			    Settings::IsEnabled() && Settings::IsEnableNPCs()) {
				HeadgearInspector::OnNPCItemEquipped(a_this);
			}
		}
	}

	void InstallHooks()
	{
		static std::atomic<bool> installed{ false };
		if (installed.exchange(true, std::memory_order_acq_rel)) {
			return;
		}

		const std::size_t faceGenOnVisibleSlot = REL::Relocate(0x34, 0x34, 0x35);
		const std::size_t playerUpdateSlot = REL::Relocate(0x0AD, 0x0AD, 0x0AF);
		const std::size_t onItemEquippedSlot = REL::Relocate(0x0B2, 0x0B2, 0x0B4);
		constexpr std::size_t characterSet3DSlot = 0x06C;

		REL::Relocation<std::uintptr_t> faceGenVtbl{ RE::BSFaceGenNiNode::VTABLE[0] };
		g_origFaceGenOnVisible = faceGenVtbl.write_vfunc(faceGenOnVisibleSlot, Hook_FaceGenOnVisible);

		REL::Relocation<std::uintptr_t> playerVtbl{ RE::PlayerCharacter::VTABLE[0] };
		g_origPlayerUpdate = playerVtbl.write_vfunc(playerUpdateSlot, Hook_PlayerUpdate);
		g_origPlayerOnItemEquipped = playerVtbl.write_vfunc(onItemEquippedSlot, Hook_PlayerOnItemEquipped);

		REL::Relocation<std::uintptr_t> characterVtbl{ RE::Character::VTABLE[0] };
		g_origCharacterSet3D = characterVtbl.write_vfunc(characterSet3DSlot, Hook_CharacterSet3D);
		g_origCharacterOnItemEquipped = characterVtbl.write_vfunc(onItemEquippedSlot, Hook_CharacterOnItemEquipped);

		logs::info(
			"[HairSolver] Installed vtable hooks: BSFaceGenNiNode::OnVisible(0x{:X} -> 0x{:X}), PlayerCharacter::Update(0x{:X} -> 0x{:X}), PlayerCharacter::OnItemEquipped(0x{:X} -> 0x{:X}), Character::Set3D(0x{:X} -> 0x{:X}), Character::OnItemEquipped(0x{:X} -> 0x{:X})",
			faceGenOnVisibleSlot,
			g_origFaceGenOnVisible.address(),
			playerUpdateSlot,
			g_origPlayerUpdate.address(),
			onItemEquippedSlot,
			g_origPlayerOnItemEquipped.address(),
			characterSet3DSlot,
			g_origCharacterSet3D.address(),
			onItemEquippedSlot,
			g_origCharacterOnItemEquipped.address());
		if (IsHairPositionerLoaded()) {
			logs::info("[HairSolver] Hair Positioner found: fitting the player's hair from where it moves it");
		}
	}

	bool HasActiveDeformation() noexcept
	{
		return g_activeDeformationCount.load(std::memory_order_acquire) > 0;
	}

	void NoteMainThread() noexcept
	{
		g_mainThreadId.store(std::this_thread::get_id(), std::memory_order_relaxed);
	}

	bool IsOnMainThread() noexcept
	{
		const auto mainId = g_mainThreadId.load(std::memory_order_relaxed);
		return mainId == std::thread::id{} || mainId == std::this_thread::get_id();
	}

	void WarnIfOffMainThread(const char* a_where, RE::FormID a_actorID)
	{
		if (IsOnMainThread()) {
			return;
		}
		const auto count = g_offMainThreadWarnings.fetch_add(1, std::memory_order_relaxed);
		if (count >= kMaxOffMainThreadWarnings) {
			return;
		}
		logs::warn(
			"[HairSolver] {} for actor 0x{:08X} ran off the main thread (thread hash 0x{:X}); hair GPU buffer swaps may race the renderer{}",
			a_where ? a_where : "<unknown>",
			a_actorID,
			std::hash<std::thread::id>{}(std::this_thread::get_id()),
			count + 1 == kMaxOffMainThreadWarnings ? " (further warnings suppressed)" : "");
	}

	void ClearBackupCache()
	{
		std::vector<std::pair<std::string, std::size_t>> staticLogs;
		std::vector<std::string>                         ibLogs;
		{
			std::scoped_lock lock(g_cacheMutex);
			for (auto& [actorID, state] : g_actorStates) {
				RestoreActorStaticHairLocked(actorID, state, staticLogs);
				RestoreActorIBsLocked(actorID, state, ibLogs);
			}
			g_actorStates.clear();
			g_activeFaceNodeToActor.clear();
			g_patchedStaticVBToActor.clear();
			g_patchedIBToActor.clear();
			g_singleActiveFaceNode.store(nullptr, std::memory_order_release);
			g_activeDeformationCount.store(0, std::memory_order_release);
		}
		ClearFitMemos();
		if (Settings::IsDebugLogging()) {
			for (const auto& [name, partCount] : staticLogs) {
				logs::info(
					"  [HairSolver:VB] Restored original VB on '{}' ({} partition(s))",
					name,
					partCount);
			}
			for (const auto& name : ibLogs) {
				logs::info("  [HairSolver:IBTrim] Restored original IB on '{}'", name);
			}
			logs::info("[HairSolver] Cleared hair vertex backup cache");
		}
	}

	void CleanupActor(RE::FormID a_actorID)
	{
		if (a_actorID == 0) {
			return;
		}
		std::vector<std::pair<std::string, std::size_t>> staticLogs;
		std::vector<std::string>                         ibLogs;
		bool                                             removed = false;
		{
			std::scoped_lock lock(g_cacheMutex);
			if (auto it = g_actorStates.find(a_actorID); it != g_actorStates.end()) {
				RestoreActorStaticHairLocked(a_actorID, it->second, staticLogs);
				RestoreActorIBsLocked(a_actorID, it->second, ibLogs);
				g_actorStates.erase(it);
				RefreshActiveFaceNodeIndexLocked();
				removed = true;
			}
		}
		if (removed && Settings::IsDebugLogging()) {
			logs::info("[HairSolver] Cleaned up cached state for actor 0x{:08X} (staticRestored={}, ibRestored={})",
				a_actorID, staticLogs.size(), ibLogs.size());
		}
	}

	void CleanupAllNPCs(RE::FormID a_playerFormID)
	{
		std::vector<std::pair<std::string, std::size_t>> staticLogs;
		std::vector<std::string>                         ibLogs;
		std::size_t                                      removedCount = 0;
		{
			std::scoped_lock lock(g_cacheMutex);
			for (auto it = g_actorStates.begin(); it != g_actorStates.end();) {
				if (it->first != a_playerFormID) {
					RestoreActorStaticHairLocked(it->first, it->second, staticLogs);
					RestoreActorIBsLocked(it->first, it->second, ibLogs);
					it = g_actorStates.erase(it);
					++removedCount;
				} else {
					++it;
				}
			}
			if (removedCount > 0) {
				RefreshActiveFaceNodeIndexLocked();
			}
		}
		if (removedCount > 0 && Settings::IsDebugLogging()) {
			logs::info("[HairSolver] Cleaned up {} NPC actor state(s)", removedCount);
		}
	}

	void RestoreActorHair(RE::FormID a_actorID)
	{
		struct RestoreLog
		{
			std::string   name;
			std::uint32_t verts{ 0 };
			bool          unmoved{ false };  // handed back without the other mod's move, for it to redo
		};
		std::vector<RestoreLog>                          restoredLogs;
		std::vector<std::pair<std::string, std::size_t>> staticLogs;
		std::vector<std::string>                         ibLogs;

		{
			std::scoped_lock lock(g_cacheMutex);
			auto             actorIt = g_actorStates.find(a_actorID);
			if (actorIt == g_actorStates.end()) {
				return;
			}

			auto& actorState = actorIt->second;
			actorState.appliedFitInputs = 0;
			actorState.solvedPartitions.clear();
			RestoreActorStaticHairLocked(a_actorID, actorState, staticLogs);
			RestoreActorIBsLocked(a_actorID, actorState, ibLogs);

			// Restore through each backup's own NiPointer rather than the shapes currently found under the face
			// node: on an armor change the engine can detach the hair before this runs, and skipping those
			// shapes would leave the hood-fitted positions in place when the same shape is reattached.
			for (auto& [shapeKey, backup] : actorState.dynamicBackups) {
				const bool wasModified = backup.isDeformed || backup.hasActiveDeformation;
				if (wasModified && backup.shapeRef.get() == shapeKey) {
					// First see what is in the buffer now: another mod may have moved the hair since the last check, and
					// writing older positions over that would make it move them a second time.
					InspectDynamicBufferLocked(backup, backup.shapeRef.get());
				}
				const auto& restoreTo = HairBase::PositionsToRestore(backup.originalPositions, backup.takenFit);
				backup.hasActiveDeformation = false;
				backup.deformedVec4.clear();

				auto* shape = backup.shapeRef.get();
				if (!wasModified || !shape || shape != shapeKey) {
					continue;
				}

				const auto vertCount = shape->GetTrishapeRuntimeData().vertexCount;
				auto&      dynData = shape->GetDynamicTrishapeRuntimeData();

				if (vertCount != backup.vertexCount || restoreTo.size() < vertCount) {
					continue;
				}

				bool restored = false;
				{
					RE::BSSpinLockGuard locker(dynData.lock);
					if (dynData.dynamicData &&
					    dynData.dynamicData == backup.dynamicDataPtr &&
					    dynData.dataSize >= static_cast<std::uint32_t>(vertCount) * 16u) {
						auto* floats = static_cast<float*>(dynData.dynamicData);
						for (std::uint16_t i = 0; i < vertCount; ++i) {
							floats[i * 4 + 0] = restoreTo[i].x;
							floats[i * 4 + 1] = restoreTo[i].y;
							floats[i * 4 + 2] = restoreTo[i].z;
							// Strictly preserve floats[i * 4 + 3] (w)
						}
						dynData.frameCount = 0;
						restored = true;
					}
				}

				if (restored) {
					backup.isDeformed = false;
					restoredLogs.push_back({ backup.shapeName, vertCount, backup.takenFit.Active() });
				}
			}

			// Clear all dynamic backups (including any shapes already detached/replaced by the engine)
			// so no stale/orphaned BSDynamicTriShape entry or NiPointer can linger after unequip.
			actorState.dynamicBackups.clear();
			RefreshActiveFaceNodeIndexLocked();
		}

		if (Settings::IsDebugLogging()) {
			for (const auto& entry : restoredLogs) {
				logs::info(
					"  [HairSolver] Restored {} original vertices on '{}'{}",
					entry.verts,
					entry.name,
					entry.unmoved ? " (as they were before the hair-moving mod, which had taken the fitted hair as its starting point)" : "");
			}
			for (const auto& [name, partCount] : staticLogs) {
				logs::info(
					"  [HairSolver:VB] Restored original VB on '{}' ({} partition(s))",
					name,
					partCount);
			}
			for (const auto& name : ibLogs) {
				logs::info("  [HairSolver:IBTrim] Restored original IB on '{}'", name);
			}
		}
	}

	bool HasHeadBone(RE::BSGeometry* a_geom)
	{
		RE::NiTransform dummy;
		return FindHeadBoneSkinToBone(a_geom, dummy);
	}

	bool IsCollisionProxyGeometry(RE::BSGeometry* a_geom)
	{
		if (!a_geom) {
			return true;
		}

		const char* name = a_geom->name.c_str();
		if (name && name[0] != '\0') {
			constexpr std::string_view kPrefix = "Virtual";
			std::string_view             sv(name);
			if (sv.size() >= kPrefix.size()) {
				bool startsWithVirtual = true;
				for (std::size_t i = 0; i < kPrefix.size(); ++i) {
					if (std::tolower(static_cast<unsigned char>(sv[i])) !=
					    std::tolower(static_cast<unsigned char>(kPrefix[i]))) {
						startsWithVirtual = false;
						break;
					}
				}
				if (startsWithVirtual) {
					return true;
				}
			}
		}

		if (a_geom->GetGeometryRuntimeData().shaderProperty.get() == nullptr) {
			return true;
		}

		return false;
	}

	void LogStaticHairLayout(RE::BSGeometry* a_geom)
	{
		if (!a_geom) {
			return;
		}

		const auto* rtti = a_geom->GetRTTI();
		const char* rttiName = rtti ? rtti->GetName() : "<null>";
		const auto& geomData = a_geom->GetGeometryRuntimeData();
		const auto* shader = geomData.shaderProperty.get();
		const char* shaderRtti = (shader && shader->GetRTTI()) ? shader->GetRTTI()->GetName() : "<null>";

		std::uint16_t vtxCount = 0;
		std::uint16_t triCount = 0;
		if (auto* triShape = a_geom->AsTriShape()) {
			const auto& tsData = triShape->GetTrishapeRuntimeData();
			vtxCount = tsData.vertexCount;
			triCount = tsData.triangleCount;
		}

		std::string dismemberInfo = "none";
		if (auto* dismember = netimmerse_cast<RE::BSDismemberSkinInstance*>(geomData.skinInstance.get())) {
			const auto& rd = dismember->GetRuntimeData();
			if (rd.partitions && rd.numPartitions > 0 && rd.numPartitions < 256) {
				dismemberInfo.clear();
				for (std::int32_t i = 0; i < rd.numPartitions; ++i) {
					if (i > 0) {
						dismemberInfo += ", ";
					}
					dismemberInfo += std::format("{}(vis={})", rd.partitions[i].slot, rd.partitions[i].visible ? 1 : 0);
				}
			}
		}

		RE::NiTransform headBoneTransform;
		const bool      hasHeadBone = FindHeadBoneSkinToBone(a_geom, headBoneTransform);

		const auto* skinInst = geomData.skinInstance.get();
		const auto* skinPart = skinInst ? skinInst->skinPartition.get() : nullptr;

		logs::info(
			"  [StaticHairLayout] '{}' rtti={} culled={} verts={} tris={} shader={} headBone={} dismember=[{}] skinPart={} rendererData={}",
			SafeStr(a_geom->name.c_str()),
			rttiName,
			a_geom->GetAppCulled(),
			vtxCount,
			triCount,
			shaderRtti,
			hasHeadBone,
			dismemberInfo,
			skinPart != nullptr,
			geomData.rendererData != nullptr);

		if (skinPart && skinPart->partitions.data() && skinPart->numPartitions > 0) {
			const auto*         parts = skinPart->partitions.data();
			const std::uint32_t numParts = (std::min)(skinPart->numPartitions, 32u);
			for (std::uint32_t p = 0; p < numParts; ++p) {
				const auto& part = parts[p];
				auto*       td = part.buffData;
				if (!td) {
					logs::info(
						"    part[{}] buffData=null verts={} tris={} triList={}",
						p,
						part.vertices,
						part.triangles,
						part.triList != nullptr);
					continue;
				}

				auto                vdesc = td->vertexDesc;
				const std::uint32_t stride = vdesc.GetSize();
				const std::uint32_t posOff = vdesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_POSITION);
				const std::uint32_t posBytes = ComputePositionByteWidth(vdesc, stride);
				std::uint32_t       vbBytes = 0;
				std::uint32_t       ibBytes = 0;
				if (td->vertexBuffer) {
					REX::W32::D3D11_BUFFER_DESC vbDesc{};
					td->vertexBuffer->GetDesc(&vbDesc);
					vbBytes = vbDesc.byteWidth;
				}
				if (td->indexBuffer) {
					REX::W32::D3D11_BUFFER_DESC ibDesc{};
					td->indexBuffer->GetDesc(&ibDesc);
					ibBytes = ibDesc.byteWidth;
				}

				logs::info(
					"    part[{}] rawVtx={} rawIdx={} triList={} stride={} posOff={} posBytes={} fullPrec={} skinned={} vbBytes={} ibBytes={} verts={} tris={}",
					p,
					td->rawVertexData != nullptr,
					td->rawIndexData != nullptr,
					part.triList != nullptr,
					stride,
					posOff,
					posBytes,
					vdesc.HasFlag(RE::BSGraphics::Vertex::VF_FULLPREC),
					vdesc.HasFlag(RE::BSGraphics::Vertex::VF_SKINNED),
					vbBytes,
					ibBytes,
					part.vertices,
					part.triangles);
			}
		}
	}

	SolveOutcome ApplyAntiClipping(
		RE::Actor*                                 a_actor,
		RE::TESObjectARMO*                         a_headgear,
		RE::TESObjectARMO*                         a_circlet,
		RE::BSFaceGenNiNode*                       a_faceNode,
		const std::vector<RE::BSDynamicTriShape*>& a_dynamicHairShapes,
		const std::vector<RE::BSGeometry*>&        a_staticHairGeoms,
		bool                                       a_isPreClassifiedHood,
		bool                                       a_forceOpenHelmet,
		bool                                       a_hasBodySlot)
	{
		const std::int32_t circletMode = a_circlet ? Settings::GetCircletMode() : 0;
		if (!a_actor || (!a_headgear && circletMode == 0) || (a_dynamicHairShapes.empty() && a_staticHairGeoms.empty())) {
			return a_headgear && a_isPreClassifiedHood && !a_forceOpenHelmet && Settings::GetHoodHairMode() == 1
			           ? SolveOutcome::kAppliedHoodMode
			           : SolveOutcome::kAppliedOpenHelmet;
		}

		const RE::FormID actorID = a_actor->GetFormID();
		const auto       startTime = std::chrono::steady_clock::now();
		const float      basePushMargin = Settings::GetPushMargin();
		const float      smpPushMargin = Settings::GetSmpPushMargin();
		const bool       debugLog = Settings::IsDebugLogging();

		// The helmet or hood (a_headgear) is optional when a circlet is fitted: the circlet can be worn alone.
		AABB helmetAABB;
		bool helmetReshaped = false;
		bool circletReshaped = false;
		auto helmetTris = a_headgear ? ExtractHelmetTrianglesInHeadSpace(a_actor, a_headgear, a_hasBodySlot, helmetAABB, helmetReshaped) : std::vector<Triangle>{};
		if (a_headgear && helmetTris.empty()) {
			return SolveOutcome::kNoHelmetGeometry;
		}
		AABB circletAABB;
		auto circletTris = circletMode != 0 ? ExtractHelmetTrianglesInHeadSpace(a_actor, a_circlet, false, circletAABB, circletReshaped) : std::vector<Triangle>{};
		const bool hasHelmet = !helmetTris.empty();
		const bool hasCirclet = !circletTris.empty();
		if (!hasHelmet && !hasCirclet) {
			return SolveOutcome::kNoHelmetGeometry;
		}

		const std::int32_t hoodModeSetting = Settings::GetHoodHairMode();
		const bool         drapeHood = hasHelmet && !a_forceOpenHelmet && (helmetAABB.min.z < Settings::GetHoodDrapeThresholdZ());
		const bool         detectedAsHood = hasHelmet && !a_forceOpenHelmet && (a_isPreClassifiedHood || drapeHood);

		if (detectedAsHood && hoodModeSetting == 0) {
			if (debugLog) {
				logs::info(
					"  [HairSolver] Headgear '{}' detected as hood (pre={} drape={} minZ={:.2f}) with iHoodHairMode=0 — hiding hair",
					SafeStr(a_headgear->GetName()),
					a_isPreClassifiedHood,
					drapeHood,
					helmetAABB.min.z);
			}
			return SolveOutcome::kDegradedToHidden;
		}

		const bool  activeHoodMode = detectedAsHood && (hoodModeSetting == 1);
		const float rimFeatherHeight = activeHoodMode ? 0.0f : Settings::GetRimFeatherHeight();
		const float rimSlopeFactor = activeHoodMode ? 0.0f : Settings::GetRimSlopeFactor();
		const bool  lockCoveredSmp = hasHelmet && (activeHoodMode ? !Settings::IsHoodHairPhysics() : Settings::IsLockCoveredSmpHair());
		const float smpLockBlendDist = Settings::GetSmpLockBlendDistance();
		const bool  cullDeepCoveredSmp = hasHelmet && Settings::IsCullCoveredSmpHair();
		const float coveredCullDepth = Settings::GetCoveredHairCullDepth();
		const float circletFeatherHeight = Settings::GetCircletFeatherHeight();
		FitCacheStats cacheStats;

		const auto totalHelmetTris = helmetTris.size();
		if (debugLog && hasHelmet) {
			logs::info(
				"  [HairSolver] Actor 0x{:08X} Helmet '{}' totalTris={} hood={} (pre={} drape={} mode={}) headBoneSpaceAABB min=({:.2f}, {:.2f}, {:.2f}) max=({:.2f}, {:.2f}, {:.2f})",
				actorID,
				SafeStr(a_headgear->GetName()),
				totalHelmetTris,
				activeHoodMode,
				a_isPreClassifiedHood,
				drapeHood,
				hoodModeSetting,
				helmetAABB.min.x, helmetAABB.min.y, helmetAABB.min.z,
				helmetAABB.max.x, helmetAABB.max.y, helmetAABB.max.z);
		}

		static_assert(sizeof(Triangle) == 18 * sizeof(float), "Triangle is hashed as raw bytes and must have no padding");
		const std::uint64_t helmetHash = FitHasher().Vector(helmetTris).Finish();
		auto                helmetBVH = FindOrBuildBVH(g_helmetBVHMemo, helmetHash, std::move(helmetTris), cacheStats);

		std::shared_ptr<const HelmetBVH> headBVHRef;
		std::uint64_t                    headHash = 0;
		std::size_t                      headTriCount = 0;
		AABB                             headAABB;
		const RE::NiPoint3               origin = BuildHeadContextInHeadSpace(
			a_actor, a_faceNode, hasHelmet ? helmetAABB : circletAABB, headBVHRef, headHash, cacheStats, headTriCount, &headAABB);
		const HelmetBVH& headBVH = *headBVHRef;

		// A split or battered helmet is fitted without the metal under the skin (see CutSunkenMetal). When the helmet
		// hides the head, there is no skin to cover that metal, and it shows. A helmet without added vertices is not damaged:
		// some undamaged ones lie inside the skull just as far, and their hair has to stay under the metal.
		const auto wholeHelmetBVH = helmetBVH;
		const bool lostOneSide = hasHelmet && !activeHoodMode && !headBVH.Empty() && HasLostOneSide(*helmetBVH, origin);
		bool       brokenHelmet = lostOneSide;
		if (hasHelmet && !activeHoodMode && !headBVH.Empty() && (lostOneSide || (helmetReshaped && IsArmorDestructionLoaded() && !HidesHead(a_actor, a_headgear)))) {
			const std::uint64_t cutKey = FitHasher().Value(helmetHash).Value(headHash).Value(origin).Finish();
			auto                cutShell = g_cutShellMemo.Find(cutKey);
			cacheStats.Count(cutShell != nullptr);
			if (!cutShell) {
				cutShell = g_cutShellMemo.Insert(cutKey, CutSunkenMetal(*helmetBVH, headBVH, origin));
			}
			brokenHelmet = lostOneSide || cutShell->holeArea > kMinHoleArea;
			if (debugLog) {
				logs::info("  [HairSolver] Metal under the skin: {:.1f} square units, vertices added by another mod: {}{}", cutShell->holeArea, helmetReshaped, brokenHelmet ? " — fitting the hair without it" : "");
			}
			if (brokenHelmet) {
				helmetBVH = std::shared_ptr<const HelmetBVH>(cutShell, &cutShell->bvh);
			}
		}
		const HelmetBVH& bvh = *helmetBVH;

		RE::NiPoint3 circletOrigin = origin;
		if (headAABB.IsValid()) {
			const float halfWidth = 0.5f * (headAABB.max.x - headAABB.min.x);
			const float maxCraniumZ = (std::max)(origin.z, headAABB.max.z - 2.0f);
			circletOrigin.z = std::clamp(headAABB.max.z - halfWidth, origin.z, maxCraniumZ);
		} else if (circletAABB.IsValid()) {
			circletOrigin.z = std::clamp(0.5f * (circletAABB.min.z + circletAABB.max.z), origin.z, origin.z + 4.0f);
		}

		const bool wantRimProfile = hasHelmet && !activeHoodMode && (rimFeatherHeight > 0.0f || rimSlopeFactor > 0.0f);
		const bool closeEarOpenings = hasHelmet && !activeHoodMode && Settings::IsCloseEarOpenings();
		const bool easeAtOpenings = hasHelmet && Settings::IsEaseHairAtOpenings();
		// Fitted positions per hair geometry, for hiding hair that would still reach outside the helmet shell.
		const bool hideOutsideShell = hasHelmet && !activeHoodMode && Settings::IsHideHairOutsideHelmet();

		// Everything the cached stages read besides the hair itself (see FitHasher).
		const std::uint64_t sceneKey = FitHasher()
		                                   .Value(helmetHash)
		                                   .Vector(circletTris)
		                                   .Value(headHash)
		                                   .Value(helmetAABB)
		                                   .Value(circletAABB)
		                                   .Value(headAABB)
		                                   .Value(origin)
		                                   .Value(circletOrigin)
		                                   .Value(hasHelmet)
		                                   .Value(hasCirclet)
		                                   .Value(activeHoodMode)
		                                   .Value(circletMode)
		                                   .Value(basePushMargin)
		                                   .Value(smpPushMargin)
		                                   .Value(rimFeatherHeight)
		                                   .Value(rimSlopeFactor)
		                                   .Value(lockCoveredSmp)
		                                   .Value(smpLockBlendDist)
		                                   .Value(cullDeepCoveredSmp)
		                                   .Value(coveredCullDepth)
		                                   .Value(circletFeatherHeight)
		                                   .Value(wantRimProfile)
		                                   .Value(closeEarOpenings)
		                                   .Value(easeAtOpenings)
		                                   .Value(hideOutsideShell)
		                                   .Value(brokenHelmet)
		                                   .Finish();

		// The scene key plus the hair objects and buffers the fit goes onto. A rebuild of an actor's 3D usually brings
		// two refreshes (the helmet 3D change, then the 3D update event), and the second one re-fitted the very same
		// objects. Skip a solve when the open-helmet fit from the last one is still fully in place.
		FitHasher fitInputsHasher;
		fitInputsHasher.Value(sceneKey).Value(reinterpret_cast<std::uintptr_t>(a_faceNode));
		for (auto* shape : a_dynamicHairShapes) {
			fitInputsHasher.Value(reinterpret_cast<std::uintptr_t>(shape));
			if (shape) {
				fitInputsHasher.Value(reinterpret_cast<std::uintptr_t>(shape->GetDynamicTrishapeRuntimeData().dynamicData))
					.Value(shape->GetTrishapeRuntimeData().vertexCount);
			}
		}
		for (auto* geom : a_staticHairGeoms) {
			fitInputsHasher.Value(reinterpret_cast<std::uintptr_t>(geom));
			if (geom) {
				const auto& geomData = geom->GetGeometryRuntimeData();
				const auto* skinInst = geomData.skinInstance.get();
				fitInputsHasher.Value(reinterpret_cast<std::uintptr_t>(skinInst ? skinInst->skinPartition.get() : nullptr))
					.Value(reinterpret_cast<std::uintptr_t>(geomData.rendererData));
			}
		}
		const std::uint64_t fitInputs = fitInputsHasher.Finish();

		if (!activeHoodMode) {
			bool fitInPlace = false;
			{
				std::scoped_lock lock(g_cacheMutex);
				if (auto it = g_actorStates.find(actorID); it != g_actorStates.end()) {
					fitInPlace = it->second.appliedFitInputs == fitInputs && IsAppliedFitIntactLocked(it->second, a_dynamicHairShapes);
				}
			}
			if (fitInPlace) {
				if (debugLog) {
					logs::info(
						"  [HairSolver] Same helmet, head, hair objects and settings as the fit already on the hair, which is still in place — skipped re-solve ({:.2f} ms)",
						std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - startTime).count());
				}
				return SolveOutcome::kAppliedOpenHelmet;
			}
		}

		{
			std::vector<std::pair<std::string, std::size_t>> prevStaticLogs;
			std::vector<std::string>                         prevIBLogs;
			{
				std::scoped_lock lock(g_cacheMutex);
				auto&            actorState = g_actorStates[actorID];
				actorState.faceNode = a_faceNode;
				actorState.appliedFitInputs = 0;
				RestoreActorStaticHairLocked(actorID, actorState, prevStaticLogs);
				RestoreActorIBsLocked(actorID, actorState, prevIBLogs);
				actorState.solvedPartitions.clear();
				for (auto* geom : a_staticHairGeoms) {
					const auto* skinInst = geom && !IsCollisionProxyGeometry(geom) ? geom->GetGeometryRuntimeData().skinInstance.get() : nullptr;
					if (skinInst) {
						actorState.solvedPartitions.emplace_back(RE::NiPointer<RE::BSGeometry>(geom), skinInst->skinPartition);
					}
				}
				RefreshActiveFaceNodeIndexLocked();
			}
		}
		bool fitComplete = true;  // false when some hair was left unfitted for a reason a later solve might not hit

		CircletProfile      circletProfile;
		AzimuthalRimProfile rimProfile;
		HelmetCoverGrid     coverGrid;
		BrokenShellEdge     brokenEdge;
		OpeningEdge         openingEdge;
		const auto          cachedScene = g_sceneFitMemo.Find(sceneKey);
		cacheStats.Count(cachedScene != nullptr);
		if (cachedScene) {
			circletProfile = cachedScene->circletProfile;
			coverGrid = cachedScene->coverGrid;
			rimProfile = cachedScene->rimProfile;
			brokenEdge = cachedScene->brokenEdge;
			openingEdge = cachedScene->openingEdge;
		} else {
			if (hasCirclet) {
				HelmetBVH circletBVH;
				circletBVH.Build(circletTris);
				circletProfile = BuildCircletProfile(circletBVH, circletTris, headBVH, circletOrigin, circletMode == 2, circletFeatherHeight);
			}
			if (wantRimProfile || closeEarOpenings || easeAtOpenings) {
				coverGrid = SampleHelmetCoverGrid(bvh, origin, helmetAABB, closeEarOpenings || easeAtOpenings ? HelmetCoverGrid::kSphereRows : 0);
				HelmetCoverGrid wornGrid;
				if (easeAtOpenings) {
					wornGrid = brokenHelmet ? SampleHelmetCoverGrid(*wholeHelmetBVH, origin, helmetAABB, HelmetCoverGrid::kSphereRows) : coverGrid;
				}
				if (closeEarOpenings) {
					// Before the rim profile, so hair below a closed ear slot feathers back out like hair below the rim.
					CloseEarOpenings(coverGrid, headBVH, origin);
				}
				if (easeAtOpenings) {
					openingEdge = FindOpeningEdge(coverGrid, wornGrid, headBVH, origin, lostOneSide);
					coverGrid.enclosed = openingEdge.enclosed;
				}
				if (wantRimProfile) {
					rimProfile = BuildAzimuthalRimProfile(coverGrid);
				}
			}
			rimProfile.hood = activeHoodMode;
			if (brokenHelmet) {
				brokenEdge = FindBrokenShellEdge(bvh, *wholeHelmetBVH, origin, helmetAABB, lostOneSide);
			}
			g_sceneFitMemo.Insert(sceneKey, SceneFitResult{ circletProfile, coverGrid, rimProfile, brokenEdge, openingEdge });
		}

		if (hasCirclet) {
			const std::size_t circletTriCount = circletTris.size();
			if (debugLog) {
				float lowE = 1e30f, highE = -1e30f, minIn = 1e30f, maxIn = -1e30f, minOut = 1e30f, maxOut = -1e30f, maxThick = 0.0f;
				for (std::size_t b = 0; b < CircletProfile::kBins; ++b) {
					if (circletProfile.hasBand[b]) {
						lowE = (std::min)(lowE, circletProfile.lowElev[b]);
						highE = (std::max)(highE, circletProfile.highElev[b]);
					}
				}
				for (std::size_t i = 0; i < circletProfile.cellInnerT.size(); ++i) {
					if (circletProfile.cellInnerT[i] >= 0.0f) {
						minIn = (std::min)(minIn, circletProfile.cellInnerT[i]);
						maxIn = (std::max)(maxIn, circletProfile.cellInnerT[i]);
						minOut = (std::min)(minOut, circletProfile.cellOuterT[i]);
						maxOut = (std::max)(maxOut, circletProfile.cellOuterT[i]);
						maxThick = (std::max)(maxThick, circletProfile.cellOuterT[i] - circletProfile.cellInnerT[i]);
					}
				}
				constexpr float kRadToDeg = 57.2957795f;
				logs::info(
					"  [HairSolver:Circlet] Actor 0x{:08X} Circlet '{}' tris={} mode={} ({}) origin=({:.2f},{:.2f},{:.2f}) bandBins={}/{} rows={} elev=[{:.1f}d, {:.1f}d] innerT=[{:.2f}, {:.2f}] outerT=[{:.2f}, {:.2f}] maxThickness={:.2f} feather={:.2f} | with helmet={} hood={}",
					actorID,
					SafeStr(a_circlet->GetName()),
					circletTriCount,
					circletMode,
					circletMode == 2 ? "hair over circlet" : "circlet over hair",
					circletProfile.origin.x,
					circletProfile.origin.y,
					circletProfile.origin.z,
					circletProfile.bandBins,
					CircletProfile::kBins,
					circletProfile.rows,
					lowE * kRadToDeg,
					highE * kRadToDeg,
					minIn,
					maxIn,
					minOut,
					maxOut,
					maxThick,
					circletProfile.featherHeight,
					hasHelmet,
					activeHoodMode);
			}
		} else if (circletMode != 0 && debugLog) {
			logs::info(
				"  [HairSolver:Circlet] Actor 0x{:08X} Circlet '{}' has no head-skinned triangles (yet) — fitting without it",
				actorID,
				SafeStr(a_circlet->GetName()));
		}

		if (!brokenEdge.samples.empty() && debugLog) {
			logs::info("  [HairSolver] Broken helmet (lost one side: {}): easing the hair along its edges ({} samples)", lostOneSide, brokenEdge.samples.size());
		}

		if (easeAtOpenings && debugLog) {
			logs::info(
				"  [HairSolver] Openings: easing the hair along {} edge sample(s), {} cell(s) in eye holes",
				openingEdge.samples.size(),
				std::count(openingEdge.enclosed.begin(), openingEdge.enclosed.end(), std::uint8_t{ 1 }));
		}

		if (closeEarOpenings && debugLog) {
			std::uint32_t posXCells = 0;
			for (std::size_t r = 0; r < coverGrid.rows; ++r) {
				for (std::size_t b = 0; b < HelmetCoverGrid::kBins / 4; ++b) {
					posXCells += coverGrid.cells[coverGrid.Index(r, b)] == HelmetCoverGrid::Cell::kClosedOpening;
					posXCells += coverGrid.cells[coverGrid.Index(r, HelmetCoverGrid::kBins - 1 - b)] == HelmetCoverGrid::Cell::kClosedOpening;
				}
			}
			logs::info(
				"  [HairSolver] Ear openings: closed {} gap(s) over {} cell(s) (+X side {} / -X side {}){}{}",
				coverGrid.closedGaps,
				coverGrid.closedCells,
				posXCells,
				coverGrid.closedCells - posXCells,
				headBVH.Empty() ? " — skipped: no head mesh" : "",
				cachedScene ? " (cached: map logged when first computed)" : "");
			if (coverGrid.closedCells > 0 && !cachedScene) {
				// Top row first; columns run back, +X side, front, -X side, back (2 degrees each).
				logs::info("  [HairSolver:EarGrid] '#' shell, 'o' closed ear opening, '.' open | back > +X > front > -X > back");
				for (std::size_t r = coverGrid.rows; r-- > 0;) {
					std::string line(HelmetCoverGrid::kBins, '.');
					for (std::size_t c = 0; c < HelmetCoverGrid::kBins; ++c) {
						const std::size_t b = (c + HelmetCoverGrid::kBins * 3 / 4) % HelmetCoverGrid::kBins;
						const auto        cell = coverGrid.cells[coverGrid.Index(r, b)];
						line[c] = cell == HelmetCoverGrid::Cell::kShell ? '#' : (cell == HelmetCoverGrid::Cell::kClosedOpening ? 'o' : '.');
					}
					const std::string label = r < coverGrid.cylinderRows ?
					                              std::format("z={:6.2f}", coverGrid.zMin + static_cast<float>(r) * coverGrid.zStep) :
					                              std::format("e={:5.1f}d", static_cast<float>(r - coverGrid.SphereBaseRow()) * 2.5f);
					logs::info("  [HairSolver:EarGrid] {} {}", label, line);
				}
			}
		}
		const HelmetCoverGrid* closedOpenings = coverGrid.closedCells > 0 || !coverGrid.enclosed.empty() ? &coverGrid : nullptr;

		FittedHairPositions fittedHeadPos;
		PinnedVertices      pinnedVerts;
		const bool          keepCheckedVertices = a_actor->IsPlayerRef() && IsHairPositionerLoaded();

		// Prune any dynamic backups for shapes no longer present on this actor before solving
		{
			std::unordered_set<const RE::BSDynamicTriShape*> liveShapes(
				a_dynamicHairShapes.begin(),
				a_dynamicHairShapes.end());
			std::scoped_lock lock(g_cacheMutex);
			if (auto it = g_actorStates.find(actorID); it != g_actorStates.end()) {
				bool pruned = false;
				for (auto bIt = it->second.dynamicBackups.begin(); bIt != it->second.dynamicBackups.end();) {
					if (!liveShapes.contains(bIt->first)) {
						bIt = it->second.dynamicBackups.erase(bIt);
						pruned = true;
					} else {
						++bIt;
					}
				}
				if (pruned) {
					RefreshActiveFaceNodeIndexLocked();
				}
			}
		}

		for (auto* shape : a_dynamicHairShapes) {
			if (!shape || IsCollisionProxyGeometry(shape)) {
				continue;
			}

			std::string               shapeName;
			const void*               expectedDataPtr = nullptr;
			std::uint32_t             vertCount = 0;
			std::vector<RE::NiPoint3> originalPositions;
			bool                      newlyCached = false;

			{
				std::scoped_lock lock(g_cacheMutex);
				auto&            actorState = g_actorStates[actorID];
				actorState.faceNode = a_faceNode;
				HairBackup* backup = EnsureBackupLocked(actorState, shape, newlyCached);
				if (!backup) {
					logs::warn(
						"  [HairSolver] Failed to capture original vertices for '{}'",
						SafeStr(shape->name.c_str()));
					fitComplete = false;
					continue;
				}
				shapeName = backup->shapeName;
				expectedDataPtr = backup->dynamicDataPtr;
				vertCount = backup->vertexCount;
				originalPositions = backup->originalPositions;
			}

			if (newlyCached && debugLog) {
				logs::info(
					"  [HairSolver] Cached {} original vertices for '{}' (actor=0x{:08X})",
					vertCount,
					shapeName,
					actorID);
			}

			RE::NiTransform skinToHeadBone;
			if (!FindHeadBoneSkinToBone(shape, skinToHeadBone)) {
				if (debugLog) {
					logs::info(
						"  [HairSolver] Hair '{}' has no 'NPC Head [Head]' bone — skipping",
						shapeName);
				}
				fitComplete = false;
				continue;
			}

			const RE::NiTransform headBoneToSkin = skinToHeadBone.Invert();

			const bool  isSmp = HasSmpPhysicsBones(shape);
			const float activeMargin = isSmp ? smpPushMargin : basePushMargin;
			const bool  needFittedHead = hideOutsideShell || circletProfile.valid;

			// The circlet straddle pass reads the shape's triangles as well as its vertices.
			std::vector<std::uint16_t> shapeIndices;
			if (circletProfile.valid && vertCount > 0) {
				shapeIndices = CollectShapeTriangleIndices(shape, vertCount);
			}
			const std::uint64_t pushKey = FitHasher()
			                                  .Value(sceneKey)
			                                  .Value(std::uint32_t{ 0x44594E50u })
			                                  .Value(skinToHeadBone)
			                                  .Value(isSmp)
			                                  .Value(needFittedHead)
			                                  .Vector(originalPositions)
			                                  .Vector(shapeIndices)
			                                  .Finish();
			auto       pushResult = g_dynamicPushMemo.Find(pushKey);
			const bool pushCached = pushResult != nullptr;
			cacheStats.Count(pushCached);
			if (!pushCached) {
				DynamicPushResult r;
				r.solvedRaw = originalPositions;
				r.fittedHead.assign(needFittedHead ? vertCount : 0u, RE::NiPoint3());
				std::vector<bool> vertPushed(circletProfile.valid ? vertCount : 0u, false);
				std::vector<bool> vertCirclet(circletProfile.valid ? vertCount : 0u, false);

				for (std::uint32_t i = 0; i < vertCount; ++i) {
					const RE::NiPoint3 V = skinToHeadBone * originalPositions[i];
					auto               push = EvaluateVertexPush(
						V,
						origin,
						bvh,
						headBVH,
						rimProfile,
						brokenEdge,
						closedOpenings,
						coverGrid,
						openingEdge,
						activeMargin,
						rimFeatherHeight,
						rimSlopeFactor);
					if (circletProfile.valid) {
						push = ApplyCircletFit(V, push, circletProfile, headBVH, bvh, activeMargin);
					}
					if (needFittedHead) {
						r.fittedHead[i] = push.pushed ? push.newHeadPos : V;
					}
					if (push.pushed) {
						r.solvedRaw[i] = headBoneToSkin * push.newHeadPos;
						++r.pushedVerts;
						if (circletProfile.valid) {
							vertPushed[i] = true;
							vertCirclet[i] = push.circlet;
						}
						if (push.feathered) {
							++r.featheredVerts;
						}
						if (push.skullClamped) {
							++r.skullClampedVerts;
						}
						if (push.earOpening) {
							++r.earOpeningVerts;
						}
						if (push.circlet) {
							++r.circletVerts;
						}
						if (push.pushDist > r.maxPushDist) {
							r.maxPushDist = push.pushDist;
							r.maxPushIdx = i;
						}
					}
				}

				if (circletProfile.valid && vertCount > 0) {
					const std::vector<bool> allValid(vertCount, true);
					const auto              straddle = ApplyCircletTriangleClearance(circletProfile, headBVH, bvh, activeMargin, shapeIndices, r.fittedHead, allValid);
					if (straddle.adjustedCount > 0) {
						for (std::uint32_t i = 0; i < vertCount; ++i) {
							if (!straddle.adjusted[i]) {
								continue;
							}
							r.solvedRaw[i] = headBoneToSkin * r.fittedHead[i];
							if (!vertPushed[i]) {
								vertPushed[i] = true;
								++r.pushedVerts;
							}
							if (!vertCirclet[i]) {
								vertCirclet[i] = true;
								++r.circletVerts;
							}
							const float d = (r.fittedHead[i] - (skinToHeadBone * originalPositions[i])).Length();
							if (d > r.maxPushDist) {
								r.maxPushDist = d;
								r.maxPushIdx = i;
							}
						}
					}
				}
				const std::size_t resultBytes = (r.solvedRaw.size() + r.fittedHead.size()) * sizeof(RE::NiPoint3);
				pushResult = g_dynamicPushMemo.Insert(pushKey, std::move(r), resultBytes);
			}

			const std::vector<RE::NiPoint3>& solvedRaw = pushResult->solvedRaw;
			const std::uint32_t              pushedVerts = pushResult->pushedVerts;
			const std::uint32_t              featheredVerts = pushResult->featheredVerts;
			const std::uint32_t              skullClampedVerts = pushResult->skullClampedVerts;
			const std::uint32_t              earOpeningVerts = pushResult->earOpeningVerts;
			const std::uint32_t              circletVerts = pushResult->circletVerts;
			const std::uint32_t              maxPushIdx = pushResult->maxPushIdx;
			const float                      maxPushDist = pushResult->maxPushDist;

			bool                       wrote = false;
			bool                       activeDeform = false;
			std::vector<std::uint32_t> pinned;
			std::uint32_t              sentinelIdx = maxPushIdx;
			{
				std::scoped_lock lock(g_cacheMutex);
				auto             actorIt = g_actorStates.find(actorID);
				if (actorIt != g_actorStates.end()) {
					auto& actorState = actorIt->second;
					actorState.faceNode = a_faceNode;
					auto it = actorState.dynamicBackups.find(shape);
					if (it != actorState.dynamicBackups.end() &&
					    it->second.dynamicDataPtr == expectedDataPtr &&
					    it->second.vertexCount == vertCount &&
					    it->second.originalW.size() == vertCount) {
						std::vector<std::array<float, 4>> packed(vertCount);
						for (std::uint32_t i = 0; i < vertCount; ++i) {
							packed[i][0] = solvedRaw[i].x;
							packed[i][1] = solvedRaw[i].y;
							packed[i][2] = solvedRaw[i].z;
							packed[i][3] = it->second.originalW[i];
						}
						if (keepCheckedVertices) {
							constexpr float kMinStretch = 0.05f;
							for (const auto v : HairBase::CheckedVertices(vertCount)) {
								if ((solvedRaw[v] - originalPositions[v]).Length() > kMinStretch) {
									pinned.push_back(static_cast<std::uint32_t>(v));
								}
								packed[v][0] = originalPositions[v].x;
								packed[v][1] = originalPositions[v].y;
								packed[v][2] = originalPositions[v].z;
							}
							// The sentinel has to be a pushed vertex.
							const auto checked = HairBase::CheckedVertices(vertCount);
							if (std::find(checked.begin(), checked.end(), sentinelIdx) != checked.end()) {
								float best = 0.0f;
								for (std::uint32_t v = 0; v < vertCount; ++v) {
									const float d = (solvedRaw[v] - originalPositions[v]).SqrLength();
									if (d > best && std::find(checked.begin(), checked.end(), v) == checked.end()) {
										best = d;
										sentinelIdx = v;
									}
								}
							}
						}

						auto& dynData = shape->GetDynamicTrishapeRuntimeData();
						{
							RE::BSSpinLockGuard locker(dynData.lock);
							if (dynData.dynamicData &&
							    dynData.dynamicData == expectedDataPtr &&
							    dynData.dataSize >= vertCount * 16u) {
								std::memcpy(dynData.dynamicData, packed.data(), static_cast<std::size_t>(vertCount) * 16u);
								dynData.frameCount = 0;
								wrote = true;
							}
						}

						if (wrote) {
							activeDeform = (pushedVerts > 0 && maxPushDist > 0.1f);
							it->second.deformedVec4 = std::move(packed);
							it->second.sentinelIndex = sentinelIdx;
							it->second.isDeformed = (pushedVerts > 0);
							it->second.hasActiveDeformation = activeDeform;
							it->second.originalChanged = false;
							RefreshActiveFaceNodeIndexLocked();
						}
					}
				}
			}

			if (wrote) {
				if (hideOutsideShell) {
					fittedHeadPos[shape] = pushResult->fittedHead;
				}
				const std::size_t pinnedCount = pinned.size();
				if (!pinned.empty()) {
					pinnedVerts.emplace(shape, std::move(pinned));
				}
				if (debugLog) {
					logs::info(
						"  [HairSolver] '{}': pushed {}/{} verts (feathered={} skullClamped={} earOpening={} circlet={}) | margin={:.2f} (smp={}) | maxPush={:.3f} | sentinelIdx={} | active={}{}{}",
						shapeName,
						pushedVerts,
						vertCount,
						featheredVerts,
						skullClampedVerts,
						earOpeningVerts,
						circletVerts,
						activeMargin,
						isSmp,
						maxPushDist,
						sentinelIdx,
						activeDeform,
						pushCached ? " | cached" : "",
						pinnedCount > 0 ? std::format(" | left {} checked vert(s) unpushed for Hair Positioner", pinnedCount) : "");
				}
			} else {
				logs::warn(
					"  [HairSolver] '{}': failed to write dynamicData (pointer mismatch or null)",
					shapeName);
				fitComplete = false;
			}
		}

		if (!a_staticHairGeoms.empty()) {
			auto* device = RE::BSGraphics::Renderer::GetDevice();
			if (!device) {
				logs::warn("  [HairSolver:Static] Renderer::GetDevice() returned null — skipping static hair shapes");
				fitComplete = false;
			} else {
				const auto staticStartTime = std::chrono::steady_clock::now();

				struct StaticHairJob
				{
					std::string                            shapeName;
					RE::BSGeometry*                        geom{ nullptr };
					const RE::NiSkinPartition*             skinPart{ nullptr };
					REX::W32::ID3D11Buffer*                origVB{ nullptr };
					REX::W32::D3D11_BUFFER_DESC            origDesc{};
					std::vector<RE::BSGraphics::TriShape*> triShapes;

					RE::NiTransform           skinToHeadBone;
					RE::NiTransform           headBoneToSkin;
					float                     activeMargin{ 0.45f };
					bool                      isSmp{ false };
					std::uint32_t             vertCount{ 0 };
					std::uint32_t             actualStride{ 0 };
					std::uint32_t             posOff{ 0 };
					std::uint32_t             vbBytes{ 0 };
					bool                      isFloatPos{ false };
					std::vector<std::uint8_t> deformedBytes;

					std::uint32_t pushedVerts{ 0 };
					std::uint32_t featheredVerts{ 0 };
					std::uint32_t skullClampedVerts{ 0 };
					std::uint32_t earOpeningVerts{ 0 };
					std::uint32_t circletVerts{ 0 };
					float         maxPushDist{ 0.0f };

					// SMP hair under an open helmet: covered vertices are locked to the head bone (see
					// ApplyCoveredSmpHairLock). Cover is classified from the unpushed rest pose during the solve.
					bool                      lockToHead{ false };
					std::uint8_t              headBoneIdx{ 0 };
					std::uint32_t             skinOff{ 0 };
					std::vector<RE::NiPoint3> restHeadPos;
					std::vector<VertexCover>  cover;
					WeightLockCounts          lockCounts;

					std::vector<RE::NiPoint3> fittedHeadPos;  // when hiding hair outside the shell or straddle-fitting circlets
					std::vector<bool>         validHead;
					std::vector<bool>         vertPushed;
					std::vector<bool>         vertCirclet;
					std::vector<std::uint16_t> shapeIndices;  // for the circlet straddle pass

					std::uint64_t                           cacheKey{ 0 };
					std::shared_ptr<const StaticPushResult> cached;  // set when this exact fit was solved before
				};

				struct StaticHairChunk
				{
					std::size_t   jobIndex{ 0 };
					std::uint32_t startVert{ 0 };
					std::uint32_t endVert{ 0 };
					std::uint32_t pushedVerts{ 0 };
					std::uint32_t featheredVerts{ 0 };
					std::uint32_t skullClampedVerts{ 0 };
					std::uint32_t earOpeningVerts{ 0 };
					std::uint32_t circletVerts{ 0 };
					float         maxPushDist{ 0.0f };
				};

				// Phase 1 (Main Thread): Snapshot geometry transforms and raw vertex bytes
				std::vector<StaticHairJob>   jobs;
				std::vector<StaticHairChunk> chunks;
				std::uint32_t                totalStaticVerts = 0;

				constexpr std::uint32_t kChunkVerts = 2048;

				for (auto* geom : a_staticHairGeoms) {
					if (!geom || IsCollisionProxyGeometry(geom) || geom->AsDynamicTriShape() != nullptr) {
						continue;
					}

					const std::string shapeName = SafeStr(geom->name.c_str());
					const bool        isSmp = HasSmpPhysicsBones(geom);
					const float       activeMargin = isSmp ? smpPushMargin : basePushMargin;

					RE::NiTransform skinToHeadBone;
					std::uint32_t   headBoneIdx = 0;
					if (!FindHeadBoneSkinToBone(geom, skinToHeadBone, &headBoneIdx)) {
						if (debugLog) {
							logs::info(
								"  [HairSolver:Static] Hair '{}' has no 'NPC Head [Head]' bone — skipping",
								shapeName);
						}
						fitComplete = false;
						continue;
					}
					const RE::NiTransform headBoneToSkin = skinToHeadBone.Invert();

					const auto* skinInst = geom->GetGeometryRuntimeData().skinInstance.get();
					const auto* skinPart = skinInst ? skinInst->skinPartition.get() : nullptr;
					if (!skinPart || !skinPart->partitions.data() || skinPart->numPartitions == 0) {
						fitComplete = false;
						continue;
					}

					const auto*         parts = skinPart->partitions.data();
					const std::uint32_t numParts = (std::min)(skinPart->numPartitions, 256u);

					std::unordered_map<REX::W32::ID3D11Buffer*, std::vector<RE::BSGraphics::TriShape*>> vbGroups;
					std::vector<REX::W32::ID3D11Buffer*>                                              vbOrder;

					for (std::uint32_t p = 0; p < numParts; ++p) {
						auto* td = parts[p].buffData;
						if (!td || !td->vertexBuffer || !td->rawVertexData) {
							continue;
						}
						{
							std::scoped_lock lock(g_cacheMutex);
							if (auto vbIt = g_patchedStaticVBToActor.find(td);
							    vbIt != g_patchedStaticVBToActor.end() && vbIt->second != actorID) {
								continue;
							}
						}
						auto* origVB = td->vertexBuffer;
						auto& group = vbGroups[origVB];
						if (group.empty()) {
							vbOrder.push_back(origVB);
						}
						if (std::find(group.begin(), group.end(), td) == group.end()) {
							group.push_back(td);
						}
					}

					if (vbOrder.empty()) {
						fitComplete = false;  // no partition has its buffers yet
					}
					for (auto* origVB : vbOrder) {
						auto& triShapes = vbGroups[origVB];
						if (triShapes.empty()) {
							continue;
						}

						auto* primaryTD = triShapes.front();

						REX::W32::D3D11_BUFFER_DESC origDesc{};
						origVB->GetDesc(&origDesc);
						const std::uint32_t vbBytes = origDesc.byteWidth;

						auto          vdesc = primaryTD->vertexDesc;
						std::uint32_t actualStride = vdesc.GetSize();
						std::uint32_t vertCount = skinPart->vertexCount;

						if (vertCount > 0 && vbBytes > 0 && (vbBytes % vertCount) == 0) {
							actualStride = vbBytes / vertCount;
						} else if (actualStride > 0 && vbBytes > 0 && (vbBytes % actualStride) == 0) {
							vertCount = vbBytes / actualStride;
						}

						if (vertCount == 0 || actualStride < 6 ||
						    static_cast<std::size_t>(vertCount) * actualStride != vbBytes) {
							logs::warn(
								"  [HairSolver:Static] '{}' invalid VB geometry (vbBytes={} stride={} vertCount={})",
								shapeName,
								vbBytes,
								actualStride,
								vertCount);
							fitComplete = false;
							continue;
						}

						const std::uint32_t posOff = vdesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_POSITION);
						const std::uint32_t posByteWidth = ComputePositionByteWidth(vdesc, actualStride);
						const bool          isFloatPos =
							vdesc.HasFlag(RE::BSGraphics::Vertex::VF_FULLPREC) ||
							vdesc.HasFlag(RE::BSGraphics::Vertex::VF_SKINNED) ||
							posByteWidth >= 12;

						if ((isFloatPos && posOff + 12 > actualStride) || (!isFloatPos && posOff + 6 > actualStride)) {
							logs::warn(
								"  [HairSolver:Static] '{}' invalid vertex layout (stride={} posOff={} isFloat={})",
								shapeName,
								actualStride,
								posOff,
								isFloatPos);
							fitComplete = false;
							continue;
						}

						StaticHairJob job;
						job.shapeName = shapeName;
						job.geom = geom;
						job.skinPart = skinPart;
						job.origVB = origVB;
						job.origDesc = origDesc;
						job.triShapes = std::move(triShapes);
						job.skinToHeadBone = skinToHeadBone;
						job.headBoneToSkin = headBoneToSkin;
						job.activeMargin = activeMargin;
						job.isSmp = isSmp;
						job.vertCount = vertCount;
						job.actualStride = actualStride;
						job.posOff = posOff;
						job.vbBytes = vbBytes;
						job.isFloatPos = isFloatPos;
						job.deformedBytes.resize(vbBytes);
						std::memcpy(job.deformedBytes.data(), primaryTD->rawVertexData, vbBytes);
						if (hideOutsideShell || circletProfile.valid) {
							job.fittedHeadPos.assign(vertCount, RE::NiPoint3());
							job.validHead.assign(vertCount, false);
						}
						if (circletProfile.valid) {
							job.vertPushed.assign(vertCount, false);
							job.vertCirclet.assign(vertCount, false);
						}

						if (lockCoveredSmp && isSmp && headBoneIdx <= 0xFFu) {
							const std::uint32_t skinOff = vdesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_SKINNING);
							const auto*         skinData = skinInst->skinData.get();
							if (skinData && vdesc.HasFlag(RE::BSGraphics::Vertex::VF_SKINNED) &&
							    LooksLikeSkinningData(job.deformedBytes.data(), vertCount, actualStride, skinOff, skinData->GetBoneCount())) {
								job.lockToHead = true;
								job.headBoneIdx = static_cast<std::uint8_t>(headBoneIdx);
								job.skinOff = skinOff;
								job.restHeadPos.assign(vertCount, RE::NiPoint3());
								job.cover.assign(vertCount, VertexCover::kUnknown);
							} else if (debugLog) {
								logs::info(
									"  [HairSolver:Static] '{}' not locked: unexpected skinning layout (skinned={} stride={} skinOff={})",
									shapeName,
									vdesc.HasFlag(RE::BSGraphics::Vertex::VF_SKINNED),
									actualStride,
									skinOff);
							}
						}

						if (circletProfile.valid) {
							job.shapeIndices = CollectShapeTriangleIndices(geom, vertCount);
						}
						job.cacheKey = FitHasher()
						                   .Value(sceneKey)
						                   .Value(std::uint32_t{ 0x53544154u })
						                   .Value(skinToHeadBone)
						                   .Value(isSmp)
						                   .Value(vertCount)
						                   .Value(actualStride)
						                   .Value(posOff)
						                   .Value(isFloatPos)
						                   .Value(job.lockToHead)
						                   .Value(job.headBoneIdx)
						                   .Value(job.skinOff)
						                   .Value(!job.fittedHeadPos.empty())
						                   .Vector(job.deformedBytes)
						                   .Vector(job.shapeIndices)
						                   .Finish();
						job.cached = g_staticPushMemo.Find(job.cacheKey);
						cacheStats.Count(job.cached != nullptr);

						const std::size_t jobIndex = jobs.size();
						const bool        jobCached = job.cached != nullptr;
						jobs.push_back(std::move(job));
						totalStaticVerts += vertCount;
						if (jobCached) {
							continue;  // already solved: nothing to raycast
						}

						for (std::uint32_t s = 0; s < vertCount; s += kChunkVerts) {
							StaticHairChunk chunk;
							chunk.jobIndex = jobIndex;
							chunk.startVert = s;
							chunk.endVert = (std::min)(s + kChunkVerts, vertCount);
							chunks.push_back(chunk);
						}
					}
				}

				// Phase 2 (Worker Threads): Pure CPU raycasting over disjoint vertex chunks
				std::size_t threadCount = 1;
				if (totalStaticVerts >= 3000 && chunks.size() > 1) {
					const std::size_t hw = static_cast<std::size_t>(std::thread::hardware_concurrency());
					const std::size_t maxWorkers = (std::min)((std::max)(std::size_t{ 1 }, hw / 2), std::size_t{ 6 });
					threadCount = (std::min)(maxWorkers, chunks.size());
				}

				const auto processChunk = [&](std::size_t a_chunkIdx) {
					auto& chunk = chunks[a_chunkIdx];
					auto& job = jobs[chunk.jobIndex];

					for (std::uint32_t i = chunk.startVert; i < chunk.endVert; ++i) {
						auto* vp = job.deformedBytes.data() + static_cast<std::size_t>(i) * job.actualStride + job.posOff;
						float x = 0.0f, y = 0.0f, z = 0.0f;

						if (job.isFloatPos) {
							std::memcpy(&x, vp + 0, sizeof(float));
							std::memcpy(&y, vp + 4, sizeof(float));
							std::memcpy(&z, vp + 8, sizeof(float));
						} else {
							std::uint16_t hx = 0, hy = 0, hz = 0;
							std::memcpy(&hx, vp + 0, sizeof(std::uint16_t));
							std::memcpy(&hy, vp + 2, sizeof(std::uint16_t));
							std::memcpy(&hz, vp + 4, sizeof(std::uint16_t));
							x = HalfToFloat(hx);
							y = HalfToFloat(hy);
							z = HalfToFloat(hz);
						}

						if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
							continue;
						}

						const RE::NiPoint3 V = job.skinToHeadBone * RE::NiPoint3(x, y, z);
						if (job.lockToHead) {
							job.restHeadPos[i] = V;
							job.cover[i] = ClassifyHeadgearCover(V, origin, bvh, closedOpenings);
						}
						auto push = EvaluateVertexPush(
							V,
							origin,
							bvh,
							headBVH,
							rimProfile,
							brokenEdge,
							closedOpenings,
							coverGrid,
							openingEdge,
							job.activeMargin,
							rimFeatherHeight,
							rimSlopeFactor);
						if (circletProfile.valid) {
							push = ApplyCircletFit(V, push, circletProfile, headBVH, bvh, job.activeMargin);
						}
						if (!job.fittedHeadPos.empty()) {
							job.fittedHeadPos[i] = push.pushed ? push.newHeadPos : V;
							job.validHead[i] = true;
						}
						if (push.pushed) {
							if (!job.vertPushed.empty()) {
								job.vertPushed[i] = true;
								job.vertCirclet[i] = push.circlet;
							}
							const RE::NiPoint3 vNewRaw = job.headBoneToSkin * push.newHeadPos;
							if (job.isFloatPos) {
								std::memcpy(vp + 0, &vNewRaw.x, sizeof(float));
								std::memcpy(vp + 4, &vNewRaw.y, sizeof(float));
								std::memcpy(vp + 8, &vNewRaw.z, sizeof(float));
							} else {
								const std::uint16_t hx = FloatToHalf(vNewRaw.x);
								const std::uint16_t hy = FloatToHalf(vNewRaw.y);
								const std::uint16_t hz = FloatToHalf(vNewRaw.z);
								std::memcpy(vp + 0, &hx, sizeof(std::uint16_t));
								std::memcpy(vp + 2, &hy, sizeof(std::uint16_t));
								std::memcpy(vp + 4, &hz, sizeof(std::uint16_t));
							}
							++chunk.pushedVerts;
							if (push.feathered) {
								++chunk.featheredVerts;
							}
							if (push.skullClamped) {
								++chunk.skullClampedVerts;
							}
							if (push.earOpening) {
								++chunk.earOpeningVerts;
							}
							if (push.circlet) {
								++chunk.circletVerts;
							}
							chunk.maxPushDist = (std::max)(chunk.maxPushDist, push.pushDist);
						}
					}
				};

				if (threadCount > 1) {
					std::atomic<std::size_t> nextChunk{ 0 };
					auto                     workerLoop = [&]() {
						for (;;) {
							const std::size_t idx = nextChunk.fetch_add(1, std::memory_order_relaxed);
							if (idx >= chunks.size()) {
								break;
							}
							processChunk(idx);
						}
					};

					std::vector<std::thread> workers;
					workers.reserve(threadCount - 1);
					for (std::size_t t = 1; t < threadCount; ++t) {
						workers.emplace_back(workerLoop);
					}
					workerLoop();
					for (auto& w : workers) {
						w.join();
					}
				} else {
					for (std::size_t c = 0; c < chunks.size(); ++c) {
						processChunk(c);
					}
				}

				for (const auto& chunk : chunks) {
					auto& job = jobs[chunk.jobIndex];
					job.pushedVerts += chunk.pushedVerts;
					job.featheredVerts += chunk.featheredVerts;
					job.skullClampedVerts += chunk.skullClampedVerts;
					job.earOpeningVerts += chunk.earOpeningVerts;
					job.circletVerts += chunk.circletVerts;
					job.maxPushDist = (std::max)(job.maxPushDist, chunk.maxPushDist);
				}

				if (circletProfile.valid) {
					for (auto& job : jobs) {
						if (job.cached || job.fittedHeadPos.empty() || job.validHead.size() != job.vertCount) {
							continue;
						}
						const auto straddle = ApplyCircletTriangleClearance(
							circletProfile,
							headBVH,
							bvh,
							job.activeMargin,
							job.shapeIndices,
							job.fittedHeadPos,
							job.validHead);
						if (straddle.adjustedCount == 0) {
							continue;
						}
						for (std::uint32_t i = 0; i < job.vertCount; ++i) {
							if (!straddle.adjusted[i]) {
								continue;
							}
							auto*              vp = job.deformedBytes.data() + static_cast<std::size_t>(i) * job.actualStride + job.posOff;
							const RE::NiPoint3 vNewRaw = job.headBoneToSkin * job.fittedHeadPos[i];
							if (job.isFloatPos) {
								std::memcpy(vp + 0, &vNewRaw.x, sizeof(float));
								std::memcpy(vp + 4, &vNewRaw.y, sizeof(float));
								std::memcpy(vp + 8, &vNewRaw.z, sizeof(float));
							} else {
								const std::uint16_t hx = FloatToHalf(vNewRaw.x);
								const std::uint16_t hy = FloatToHalf(vNewRaw.y);
								const std::uint16_t hz = FloatToHalf(vNewRaw.z);
								std::memcpy(vp + 0, &hx, sizeof(std::uint16_t));
								std::memcpy(vp + 2, &hy, sizeof(std::uint16_t));
								std::memcpy(vp + 4, &hz, sizeof(std::uint16_t));
							}
							if (!job.vertPushed.empty() && !job.vertPushed[i]) {
								job.vertPushed[i] = true;
								++job.pushedVerts;
							}
							if (!job.vertCirclet.empty() && !job.vertCirclet[i]) {
								job.vertCirclet[i] = true;
								++job.circletVerts;
							}
						}
					}
				}

				// Phase 3 (Main Thread): Create D3D11 vertex buffers & swap pointers
				std::uint32_t totalStaticPushed = 0;
				std::uint32_t totalStaticFeathered = 0;
				std::uint32_t totalStaticSkullClamped = 0;
				std::uint32_t staticSwappedBuffers = 0;

				for (auto& job : jobs) {
					if (job.cached) {
						job.deformedBytes = job.cached->deformedBytes;
						job.fittedHeadPos = job.cached->fittedHeadPos;
						job.pushedVerts = job.cached->pushedVerts;
						job.featheredVerts = job.cached->featheredVerts;
						job.skullClampedVerts = job.cached->skullClampedVerts;
						job.earOpeningVerts = job.cached->earOpeningVerts;
						job.circletVerts = job.cached->circletVerts;
						job.maxPushDist = job.cached->maxPushDist;
						job.lockCounts = job.cached->lockCounts;
					} else {
						if (job.lockToHead) {
							const std::vector<float> keep = ComputeSmpLockKeepFactors(job.restHeadPos, job.cover, smpLockBlendDist);
							job.lockCounts = LockVertexWeightsToHead(
								job.deformedBytes.data(),
								job.vertCount,
								job.actualStride,
								job.skinOff,
								job.headBoneIdx,
								keep);
						}
						StaticPushResult result;
						result.deformedBytes = job.deformedBytes;
						result.fittedHeadPos = job.fittedHeadPos;
						result.pushedVerts = job.pushedVerts;
						result.featheredVerts = job.featheredVerts;
						result.skullClampedVerts = job.skullClampedVerts;
						result.earOpeningVerts = job.earOpeningVerts;
						result.circletVerts = job.circletVerts;
						result.maxPushDist = job.maxPushDist;
						result.lockCounts = job.lockCounts;
						const std::size_t resultBytes = result.deformedBytes.size() + result.fittedHeadPos.size() * sizeof(RE::NiPoint3);
						g_staticPushMemo.Insert(job.cacheKey, std::move(result), resultBytes);
					}
					if (job.pushedVerts == 0 && job.lockCounts.locked + job.lockCounts.eased == 0) {
						if (!job.fittedHeadPos.empty()) {
							fittedHeadPos.try_emplace(job.geom, std::move(job.fittedHeadPos));  // unpushed: as drawn
						}
						continue;
					}

					REX::W32::D3D11_BUFFER_DESC newDesc{};
					newDesc.byteWidth = job.vbBytes;
					newDesc.usage = REX::W32::D3D11_USAGE_DEFAULT;
					newDesc.bindFlags = REX::W32::D3D11_BIND_VERTEX_BUFFER;
					newDesc.cpuAccessFlags = 0;
					newDesc.miscFlags = 0;
					newDesc.structureByteStride = job.origDesc.structureByteStride;

					REX::W32::D3D11_SUBRESOURCE_DATA initData{};
					initData.sysMem = job.deformedBytes.data();
					initData.sysMemPitch = 0;
					initData.sysMemSlicePitch = 0;

					REX::W32::ID3D11Buffer* deformedVB = nullptr;
					const auto               hr = device->CreateBuffer(&newDesc, &initData, &deformedVB);
					if (hr < 0 || !deformedVB) {
						logs::warn(
							"  [HairSolver:Static] CreateBuffer failed for '{}' (hr=0x{:08X}, bytes={})",
							job.shapeName,
							static_cast<std::uint32_t>(hr),
							job.vbBytes);
						fitComplete = false;
						continue;
					}

					{
						std::scoped_lock lock(g_cacheMutex);

						// The backup's own references: origVB gets one here, deformedVB keeps the one CreateBuffer gave.
						job.origVB->AddRef();

						StaticHairVBBackup backup;
						backup.shapeName = job.shapeName;
						backup.shapeRef.reset(job.geom);
						backup.partitionRef.reset(const_cast<RE::NiSkinPartition*>(job.skinPart));
						backup.origVB = job.origVB;
						backup.deformedVB = deformedVB;

						for (auto* td : job.triShapes) {
							if (td && td->vertexBuffer == job.origVB) {
								// Move this slot's reference from origVB to deformedVB (see the ownership note at
								// StaticHairVBBackup); several partitions can share one vertex buffer.
								deformedVB->AddRef();
								td->vertexBuffer = deformedVB;
								job.origVB->Release();
								backup.patchedTriShapes.push_back(td);
								g_patchedStaticVBToActor[td] = actorID;
							}
						}
						if (job.isFloatPos && !backup.patchedTriShapes.empty()) {
							backup.mark = MarkRawVertices(backup.patchedTriShapes.front(), job.posOff);
						}

						g_actorStates[actorID].staticBackups.push_back(std::move(backup));
					}
					if (!job.fittedHeadPos.empty()) {
						fittedHeadPos.try_emplace(job.geom, std::move(job.fittedHeadPos));
					}

					totalStaticPushed += job.pushedVerts;
					totalStaticFeathered += job.featheredVerts;
					totalStaticSkullClamped += job.skullClampedVerts;
					++staticSwappedBuffers;

					if (debugLog) {
						logs::info(
							"  [HairSolver:Static] '{}': pushed {}/{} verts (feathered={} skullClamped={} earOpening={} circlet={}) | margin={:.2f} (smp={}) | maxPush={:.3f} | locked={} eased={} (lock={}) | swapped {} partition(s) ({} bytes){}",
							job.shapeName,
							job.pushedVerts,
							job.vertCount,
							job.featheredVerts,
							job.skullClampedVerts,
							job.earOpeningVerts,
							job.circletVerts,
							job.activeMargin,
							job.isSmp,
							job.maxPushDist,
							job.lockCounts.locked,
							job.lockCounts.eased,
							job.lockToHead,
							job.triShapes.size(),
							job.vbBytes,
							job.cached ? " | cached" : "");
					}
				}

				if (debugLog) {
					const auto   staticEndTime = std::chrono::steady_clock::now();
					const double staticMs = std::chrono::duration<double, std::milli>(staticEndTime - staticStartTime).count();
					logs::info(
						"  [HairSolver:Static] Summary: pushed {}/{} verts (feathered={} skullClamped={}) across {} swapped VB(s) using {} thread(s) in {:.2f} ms",
						totalStaticPushed,
						totalStaticVerts,
						totalStaticFeathered,
						totalStaticSkullClamped,
						staticSwappedBuffers,
						threadCount,
						staticMs);
				}
			}
		}

		if (lockCoveredSmp) {
			// Static SMP hair was locked in the static solve above.
			if (!ApplyCoveredSmpHairLock(actorID, a_dynamicHairShapes, origin, bvh, closedOpenings, smpLockBlendDist, sceneKey, cacheStats, debugLog)) {
				fitComplete = false;
			}
		}
		if (activeHoodMode) {
			HairTrimParams hoodTrim;
			hoodTrim.mode = HairTrimMode::kHoodCut;
			hoodTrim.origin = origin;
			hoodTrim.pinned = &pinnedVerts;
			ApplyHairIndexBufferTrim(actorID, a_dynamicHairShapes, a_staticHairGeoms, hoodTrim, debugLog);
		} else {
			if (hideOutsideShell || cullDeepCoveredSmp || !pinnedVerts.empty()) {
				// hideOutsideShell keeps hair under the helmet drawn (it shows through gaps in the helmet) and hides
				// only what still reaches outside the shell after the push. The deep-cover cull hides all covered SMP
				// hair instead; without the lock above, physics swings covered strands out and that hides most of it.
				HairTrimParams coverTrim;
				coverTrim.mode = HairTrimMode::kOpenHelmet;
				coverTrim.origin = origin;
				coverTrim.helmetBVH = &bvh;
				coverTrim.hideOutsideShell = hideOutsideShell;
				coverTrim.headBVH = &headBVH;
				coverTrim.fittedHeadPos = &fittedHeadPos;
				coverTrim.brokenEdge = &brokenEdge;
				coverTrim.keepHairInOpenings = IsArmorDestructionLoaded();
				coverTrim.pinned = &pinnedVerts;
				coverTrim.cullDeepCoveredSmp = cullDeepCoveredSmp;
				coverTrim.coveredCullDepth = coveredCullDepth;
				coverTrim.sceneKey = sceneKey;
				coverTrim.cacheStats = &cacheStats;
				if (!ApplyHairIndexBufferTrim(actorID, a_dynamicHairShapes, a_staticHairGeoms, coverTrim, debugLog)) {
					fitComplete = false;
				}
			}
			if (fitComplete) {
				std::scoped_lock lock(g_cacheMutex);
				if (auto it = g_actorStates.find(actorID); it != g_actorStates.end()) {
					it->second.appliedFitInputs = fitInputs;
				}
			}
		}

		if (debugLog) {
			const auto   endTime = std::chrono::steady_clock::now();
			const double solveMs = std::chrono::duration<double, std::milli>(endTime - startTime).count();
			logs::info(
				"  [HairSolver] Solve complete in {:.2f} ms (fit cache: {} hit(s), {} miss(es))",
				solveMs,
				cacheStats.hits,
				cacheStats.misses);
		}

		return activeHoodMode ? SolveOutcome::kAppliedHoodMode : SolveOutcome::kAppliedOpenHelmet;
	}

	bool IsHairChangedByOtherMod(RE::FormID a_actorID)
	{
		std::shared_lock lock(g_cacheMutex);
		const auto       it = g_actorStates.find(a_actorID);
		if (it == g_actorStates.end()) {
			return false;
		}
		const auto& state = it->second;
		return std::any_of(state.dynamicBackups.begin(), state.dynamicBackups.end(), [](const auto& a_entry) { return a_entry.second.originalChanged; }) ||
		       std::any_of(state.solvedPartitions.begin(), state.solvedPartitions.end(), [](const auto& a_entry) {
			       const auto* skinInst = a_entry.first->GetGeometryRuntimeData().skinInstance.get();
			       return !skinInst || skinInst->skinPartition != a_entry.second;
		       }) ||
		       !AreSwappedBuffersIntactLocked(state);
	}

	void ReapplyIfOverwritten(
		const char*          a_source,
		RE::BSFaceGenNiNode* a_faceNode,
		bool                 a_checkDismember)
	{
		if (!Settings::IsEnabled() || g_activeDeformationCount.load(std::memory_order_acquire) == 0 || !a_faceNode) {
			return;
		}

		struct TriggerRecord
		{
			std::string   shapeName;
			std::uint32_t sentinelIdx{ 0 };
			std::uint32_t vertCount{ 0 };
			float         delta{ 0.0f };
		};

		const bool debugLog = Settings::IsDebugLogging();
		std::vector<TriggerRecord> triggers;
		std::vector<const RE::BSDynamicTriShape*> movedShapes;  // rewritten with something other than the unfitted hair
		std::uint32_t              dismemberReenabled = 0;
		std::uint32_t              unculledCount = 0;

		{
			std::shared_lock lock(g_cacheMutex);
			const auto       faceIt = g_activeFaceNodeToActor.find(a_faceNode);
			if (faceIt == g_activeFaceNodeToActor.end()) {
				return;
			}

			const auto actorIt = g_actorStates.find(faceIt->second);
			if (actorIt == g_actorStates.end()) {
				return;
			}

			for (const auto& [shapePtr, backup] : actorIt->second.dynamicBackups) {
				if (!backup.hasActiveDeformation ||
				    !backup.shapeRef ||
				    backup.shapeRef.get() != shapePtr ||
				    backup.deformedVec4.size() != backup.vertexCount ||
				    backup.sentinelIndex >= backup.vertexCount) {
					continue;
				}

				if (!IsAttachedUnderNode(a_faceNode, shapePtr)) {
					continue;
				}

				auto* shape = const_cast<RE::BSDynamicTriShape*>(shapePtr);
				if (shape->GetTrishapeRuntimeData().vertexCount != backup.vertexCount) {
					continue;
				}

				auto& dynData = shape->GetDynamicTrishapeRuntimeData();
				{
					RE::BSSpinLockGuard locker(dynData.lock);
					if (dynData.dynamicData &&
					    dynData.dynamicData == backup.dynamicDataPtr &&
					    dynData.dataSize >= backup.vertexCount * 16u &&
					    !backup.originalChanged) {
						const auto* floats = static_cast<const float*>(dynData.dynamicData);
						const auto  distSqTo = [&](std::size_t a_v, float a_x, float a_y, float a_z) {
							const float dx = floats[a_v * 4 + 0] - a_x;
							const float dy = floats[a_v * 4 + 1] - a_y;
							const float dz = floats[a_v * 4 + 2] - a_z;
							return dx * dx + dy * dy + dz * dz;
						};
						const auto distSqToFit = [&](std::size_t a_v) {
							const auto& def = backup.deformedVec4[a_v];
							return distSqTo(a_v, def[0], def[1], def[2]);
						};
						constexpr float     kSameDistSq = HairBase::kSameVertex * HairBase::kSameVertex;
						const std::uint32_t si = backup.sentinelIndex;
						float               distSq = distSqToFit(si);
						for (const auto v : HairBase::CheckedVertices(backup.vertexCount)) {
							distSq = (std::max)(distSq, distSqToFit(v));
						}

						// The engine rebuilding the buffer brings back the unfitted hair; anything else is another mod.
						bool isOriginal = distSq > kSameDistSq;
						const std::size_t step = (std::max)(std::size_t{ 1 }, static_cast<std::size_t>(backup.vertexCount) / 16);
						for (std::size_t v = 0; isOriginal && v < backup.vertexCount; v += step) {
							const auto& o = backup.originalPositions[v];
							isOriginal = distSqTo(v, o.x, o.y, o.z) <= kSameDistSq;
						}

						if (distSq > kSameDistSq && !isOriginal) {
							movedShapes.push_back(shapePtr);
						} else if (isOriginal) {
							std::memcpy(
								dynData.dynamicData,
								backup.deformedVec4.data(),
								static_cast<std::size_t>(backup.vertexCount) * 16u);
							dynData.frameCount = 0;
							if (debugLog) {
								triggers.push_back({ backup.shapeName, si, backup.vertexCount, std::sqrt(distSq) });
							}
						}
					}
				}

				if (a_checkDismember) {
					auto* skinInst = shape->GetGeometryRuntimeData().skinInstance.get();
					auto* dismember = netimmerse_cast<RE::BSDismemberSkinInstance*>(skinInst);
					if (dismember) {
						auto& rd = dismember->GetRuntimeData();
						if (rd.partitions && rd.numPartitions > 0 && rd.numPartitions < 256) {
							for (std::int32_t i = 0; i < rd.numPartitions; ++i) {
								if (!rd.partitions[i].visible) {
									dismember->UpdateDismemberPartion(rd.partitions[i].slot, true);
									if (!rd.partitions[i].visible) {
										rd.partitions[i].visible = true;
									}
									++dismemberReenabled;
								}
							}
						}
					}

					if (shape->GetAppCulled()) {
						shape->SetAppCulled(false);
						++unculledCount;
					}
					int depth = 0;
					for (auto* p = shape->parent; p && depth < 4; p = p->parent, ++depth) {
						if (p == a_faceNode || netimmerse_cast<RE::BSFaceGenNiNode*>(p)) {
							break;
						}
						if (p->GetAppCulled()) {
							p->SetAppCulled(false);
							++unculledCount;
						}
					}
				}
			}
		}

		if (!movedShapes.empty()) {
			std::scoped_lock lock(g_cacheMutex);
			const auto       faceIt = g_activeFaceNodeToActor.find(a_faceNode);
			const auto       actorIt = faceIt != g_activeFaceNodeToActor.end() ? g_actorStates.find(faceIt->second) : g_actorStates.end();
			for (const auto* shapeKey : movedShapes) {
				if (actorIt == g_actorStates.end()) {
					break;
				}
				const auto it = actorIt->second.dynamicBackups.find(shapeKey);
				if (it == actorIt->second.dynamicBackups.end() || it->second.originalChanged || it->second.shapeRef.get() != shapeKey) {
					continue;
				}
				auto&      backup = it->second;
				auto*      shape = backup.shapeRef.get();
				const auto contents = InspectDynamicBufferLocked(backup, shape);
				if (contents != HairBase::BufferContents::kSameOriginal && contents != HairBase::BufferContents::kUnknown) {
					continue;  // still our fit, or moved: the actor's next update fits it again (IsHairChangedByOtherMod)
				}
				auto&               dynData = shape->GetDynamicTrishapeRuntimeData();
				RE::BSSpinLockGuard locker(dynData.lock);
				if (dynData.dynamicData && dynData.dynamicData == backup.dynamicDataPtr && dynData.dataSize >= backup.vertexCount * 16u) {
					std::memcpy(dynData.dynamicData, backup.deformedVec4.data(), static_cast<std::size_t>(backup.vertexCount) * 16u);
					dynData.frameCount = 0;
					if (debugLog) {
						triggers.push_back({ backup.shapeName, backup.sentinelIndex, backup.vertexCount, 0.0f });
					}
				}
			}
		}

		if (!debugLog || (triggers.empty() && dismemberReenabled == 0 && unculledCount == 0)) {
			return;
		}

		{
			std::scoped_lock logLock(g_logMutex);
			const auto       now = std::chrono::steady_clock::now();

			for (const auto& rec : triggers) {
				++g_totalSentinelTriggers;
				if (g_totalSentinelTriggers <= 5) {
					logs::info(
						"[SentinelTrigger #{}/5] hook='{}' shape='{}' sentinelIdx={} delta={:.4f} -> re-applied {} deformed verts",
						g_totalSentinelTriggers,
						a_source,
						rec.shapeName,
						rec.sentinelIdx,
						rec.delta,
						rec.vertCount);
					g_lastSummaryTime = now;
				} else {
					++g_summaryTriggerCount;
					g_lastSummaryHook = a_source;
					g_lastSummaryDelta = rec.delta;
				}
			}

			if (g_summaryTriggerCount > 0) {
				const double elapsedSec = std::chrono::duration<double>(now - g_lastSummaryTime).count();
				if (elapsedSec >= 30.0) {
					logs::info(
						"[SentinelSummary] {} overwrites caught in last {:.1f}s (total={}, lastHook='{}', lastDelta={:.4f})",
						g_summaryTriggerCount,
						elapsedSec,
						g_totalSentinelTriggers,
						g_lastSummaryHook,
						g_lastSummaryDelta);
					g_summaryTriggerCount = 0;
					g_lastSummaryTime = now;
				}
			}
		}

		if (dismemberReenabled > 0 || unculledCount > 0) {
			logs::info(
				"[SentinelUnhide] hook='{}' re-enabled dismember={} un-culled={}",
				a_source,
				dismemberReenabled,
				unculledCount);
		}
	}
}
