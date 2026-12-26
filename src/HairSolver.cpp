// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 hasaryo (Skyrim LE backport)
//
// Unified Skyrim LE (TESV.exe 1.9.32.0.8) DX9 Hair Solver:
// - Unified NiTriBasedGeom (NiTriShape + NiTriStrips) vertex push, SMP weight rim-lock, and index trimming
// - Content-addressed LRU fit & BVH memos (v1.3.8 parity) and persistent bounded worker pool (2-4 threads)
// - Neutral FaceGen base head fitting and intact-fit fast-path skip
// - Copy-on-Write isolation for shared NiGeometryData / NiSkinPartition (m_pkBuffData = nullptr on clones)
// - Strip-safe index trimming (strip-to-list conversion via verified 0x00CD3F10 / 0x00CD7870, clean strip restore)

#include "pch.h"
#include "DhhInterop.h"
#include "HairBaseTracking.h"
#include "HairSolver.h"
#include "HeadgearInspector.h"
#include "Settings.h"

#include <bit>
#include <condition_variable>
#include <list>
#include <memory>
#include <type_traits>

namespace DynamicHelmetHair::HairSolver
{
	namespace
	{
		constexpr float         kMinRayDist = 1.0f;
		constexpr float         kMinHitDist = 1.5f;
		constexpr float         kMinRadius = 2.0f;
		constexpr float         kOutsideShellTolerance = 0.02f;
		constexpr std::uint16_t kMaxDX9PartitionBones = 24u;

		constexpr std::uint16_t kDirtyVertexMask = RE::NiGeometryData::kDirty_Vertex;
		constexpr std::uint16_t kDirtyIndexMask =
			static_cast<std::uint16_t>(RE::NiGeometryData::kDirty_Indices | RE::NiGeometryData::kDirty_Triangles);

		const char* SafeStr(const char* a_str) noexcept
		{
			return (a_str && a_str[0] != '\0') ? a_str : "<unnamed>";
		}

		// ---- Fit cache (v1.3.8) ------------------------------------------------------------------------------
		// Content-addressed LRU memos for BVHs and raycasting stages so repeated 3D rebuilds (e.g. QueueNiNodeUpdate,
		// body morph or overlay refreshes) reuse computed results without re-raycasting on the main thread.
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

			std::mutex                               _mutex;
			std::size_t                              _maxEntries;
			std::size_t                              _maxBytes;
			std::size_t                              _bytes{ 0 };
			std::list<std::uint64_t>                 _order;  // most recently used first
			std::unordered_map<std::uint64_t, Entry> _entries;
		};

		struct FitCacheStats
		{
			std::uint32_t hits{ 0 };
			std::uint32_t misses{ 0 };

			void Count(bool a_hit) noexcept { ++(a_hit ? hits : misses); }
		};

		bool ContainsCaseInsensitive(std::string_view a_haystack, std::string_view a_needle)
		{
			if (a_needle.empty() || a_haystack.size() < a_needle.size()) {
				return false;
			}
			const auto it = std::search(
				a_haystack.begin(), a_haystack.end(),
				a_needle.begin(), a_needle.end(),
				[](char c1, char c2) {
					return std::tolower(static_cast<unsigned char>(c1)) ==
					       std::tolower(static_cast<unsigned char>(c2));
				});
			return it != a_haystack.end();
		}

		// =========================================================================
		// Persistent Bounded Worker Pool (2-4 threads) — eliminates 32-bit VAS stack churn
		// =========================================================================
		class BoundedWorkerPool
		{
		public:
			static BoundedWorkerPool& Get()
			{
				static BoundedWorkerPool pool;
				return pool;
			}

			template <class Fn>
			void ParallelFor(std::size_t a_count, std::size_t a_minPerThread, Fn&& a_fn)
			{
				if (a_count == 0) {
					return;
				}
				const std::size_t totalThreads = _workers.size() + 1;
				const std::size_t needed = (std::min)(
					totalThreads,
					(std::max)(std::size_t{ 1 }, a_count / (std::max)(a_minPerThread, std::size_t{ 1 })));
				if (needed <= 1) {
					a_fn(std::size_t{ 0 }, a_count);
					return;
				}

				std::unique_lock dispatchLock(_dispatchMutex);
				const std::size_t per = (a_count + needed - 1) / needed;
				std::function<void(std::size_t, std::size_t)> task(std::ref(a_fn));

				{
					std::scoped_lock lk(_queueMutex);
					_activeFn = &task;
					_ranges.clear();
					for (std::size_t w = 1; w < needed; ++w) {
						const std::size_t b = (std::min)(w * per, a_count);
						const std::size_t e = (std::min)(b + per, a_count);
						if (b < e) {
							_ranges.emplace_back(b, e);
						}
					}
					_pending = _ranges.size();
					_nextRange = 0;
				}
				_cvWork.notify_all();

				// Calling thread executes chunk 0
				a_fn(std::size_t{ 0 }, (std::min)(per, a_count));

				// Wait for worker chunks
				{
					std::unique_lock lk(_queueMutex);
					_cvDone.wait(lk, [&]() { return _pending == 0; });
					_activeFn = nullptr;
				}
			}

		private:
			BoundedWorkerPool()
			{
				const std::size_t hw = static_cast<std::size_t>(std::thread::hardware_concurrency());
				const std::size_t totalThreads = std::clamp(hw / 2, std::size_t{ 2 }, std::size_t{ 4 });
				const std::size_t workerCount = (totalThreads > 1) ? (totalThreads - 1) : 0;
				_workers.reserve(workerCount);
				for (std::size_t i = 0; i < workerCount; ++i) {
					_workers.emplace_back([this]() { WorkerLoop(); });
				}
			}

			~BoundedWorkerPool()
			{
				{
					std::scoped_lock lk(_queueMutex);
					_stop = true;
				}
				_cvWork.notify_all();
				for (auto& t : _workers) {
					if (t.joinable()) {
						t.join();
					}
				}
			}

			void WorkerLoop()
			{
				for (;;) {
					std::pair<std::size_t, std::size_t>          range{ 0, 0 };
					std::function<void(std::size_t, std::size_t)>* fn = nullptr;
					{
						std::unique_lock lk(_queueMutex);
						_cvWork.wait(lk, [&]() { return _stop || _nextRange < _ranges.size(); });
						if (_stop) {
							return;
						}
						range = _ranges[_nextRange++];
						fn = _activeFn;
					}
					if (fn) {
						(*fn)(range.first, range.second);
					}
					{
						std::scoped_lock lk(_queueMutex);
						if (--_pending == 0) {
							_cvDone.notify_one();
						}
					}
				}
			}

			std::mutex                                         _dispatchMutex;
			std::mutex                                         _queueMutex;
			std::condition_variable                            _cvWork;
			std::condition_variable                            _cvDone;
			std::vector<std::thread>                           _workers;
			std::vector<std::pair<std::size_t, std::size_t>>   _ranges;
			std::function<void(std::size_t, std::size_t)>*     _activeFn{ nullptr };
			std::size_t                                        _nextRange{ 0 };
			std::size_t                                        _pending{ 0 };
			bool                                               _stop{ false };
		};

		template <class Fn>
		void ParallelForRanges(std::size_t a_count, std::size_t a_minPerThread, Fn&& a_fn)
		{
			BoundedWorkerPool::Get().ParallelFor(a_count, a_minPerThread, std::forward<Fn>(a_fn));
		}

		// =========================================================================
		// Geometry Primitives & Helmet BVH
		// =========================================================================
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
				if (!a_other.IsValid()) return;
				Expand(a_other.min);
				Expand(a_other.max);
			}

			[[nodiscard]] bool IsValid() const noexcept
			{
				return min.x <= max.x && min.y <= max.y && min.z <= max.z;
			}

			[[nodiscard]] RE::NiPoint3 Centroid() const noexcept
			{
				return { 0.5f * (min.x + max.x), 0.5f * (min.y + max.y), 0.5f * (min.z + max.z) };
			}

			[[nodiscard]] int LongestAxis() const noexcept
			{
				const float dx = max.x - min.x;
				const float dy = max.y - min.y;
				const float dz = max.z - min.z;
				if (dx >= dy && dx >= dz) return 0;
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
					const float invD = RE::Axis(a_invDir, axis);
					float       t0 = (RE::Axis(min, axis) - RE::Axis(a_orig, axis)) * invD;
					float       t1 = (RE::Axis(max, axis) - RE::Axis(a_orig, axis)) * invD;
					if (invD < 0.0f) std::swap(t0, t1);
					tmin = t0 > tmin ? t0 : tmin;
					tmax = t1 < tmax ? t1 : tmax;
					if (tmax < tmin) return false;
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
					const float invD = RE::Axis(a_invDir, axis);
					float       t0 = (RE::Axis(min, axis) - RE::Axis(a_orig, axis)) * invD;
					float       t1 = (RE::Axis(max, axis) - RE::Axis(a_orig, axis)) * invD;
					if (invD < 0.0f) std::swap(t0, t1);
					tmin = t0 > tmin ? t0 : tmin;
					tmax = t1 < tmax ? t1 : tmax;
					if (tmax < tmin) return false;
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
			const RE::NiPoint3 pvec = RE::Cross(a_dir, e2);
			const float        det = RE::Dot(e1, pvec);

			if (std::abs(det) < kDetEps) return false;

			const float        invDet = 1.0f / det;
			const RE::NiPoint3 tvec = a_orig - a_tri.v0;
			const float        u = RE::Dot(tvec, pvec) * invDet;
			if (u < -kBaryEps || u > 1.0f + kBaryEps) return false;

			const RE::NiPoint3 qvec = RE::Cross(tvec, e1);
			const float        v = RE::Dot(a_dir, qvec) * invDet;
			if (v < -kBaryEps || (u + v) > 1.0f + kBaryEps) return false;

			const float t = RE::Dot(e2, qvec) * invDet;
			if (t <= a_tMin || t >= a_tMax) return false;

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
				if (_tris.empty()) return;
				_nodes.reserve(_tris.size() * 2);
				_nodes.emplace_back();
				BuildRecursive(0, 0, static_cast<std::uint32_t>(_tris.size()));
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
				if (_nodes.empty()) return false;

				const RE::NiPoint3 invDir{
					std::abs(a_dir.x) > 1e-12f ? (1.0f / a_dir.x) : 1e30f,
					std::abs(a_dir.y) > 1e-12f ? (1.0f / a_dir.y) : 1e30f,
					std::abs(a_dir.z) > 1e-12f ? (1.0f / a_dir.z) : 1e30f
				};

				float rootEntry = 0.0f;
				if (!_nodes[0].bounds.IntersectRay(a_orig, invDir, a_tMax, rootEntry)) return false;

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
					float               tLeft = 0.0f, tRight = 0.0f;
					const bool          hitLeft = _nodes[leftIdx].bounds.IntersectRay(a_orig, invDir, closestT, tLeft);
					const bool          hitRight = _nodes[rightIdx].bounds.IntersectRay(a_orig, invDir, closestT, tRight);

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

				if (hit) a_outT = closestT;
				return hit;
			}

			[[nodiscard]] bool IntersectFarthest(
				const RE::NiPoint3& a_orig,
				const RE::NiPoint3& a_dir,
				float               a_tMin,
				float               a_tMax,
				float&              a_outT) const noexcept
			{
				if (_nodes.empty()) return false;

				const RE::NiPoint3 invDir{
					std::abs(a_dir.x) > 1e-12f ? (1.0f / a_dir.x) : 1e30f,
					std::abs(a_dir.y) > 1e-12f ? (1.0f / a_dir.y) : 1e30f,
					std::abs(a_dir.z) > 1e-12f ? (1.0f / a_dir.z) : 1e30f
				};

				float rootEntry = 0.0f, rootExit = 0.0f;
				if (!_nodes[0].bounds.IntersectRayRange(a_orig, invDir, a_tMin, a_tMax, rootEntry, rootExit)) return false;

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
					float               lEntry = 0.0f, lExit = 0.0f, rEntry = 0.0f, rExit = 0.0f;
					const bool          hitLeft = _nodes[leftIdx].bounds.IntersectRayRange(a_orig, invDir, farthestT, a_tMax, lEntry, lExit);
					const bool          hitRight = _nodes[rightIdx].bounds.IntersectRayRange(a_orig, invDir, farthestT, a_tMax, rEntry, rExit);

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

				if (hit) a_outT = farthestT;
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
				if (RE::Axis(centroidBounds.max, axis) - RE::Axis(centroidBounds.min, axis) < 1e-6f) {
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
						return RE::Axis(a_a.centroid, axis) < RE::Axis(a_b.centroid, axis);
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

		// =========================================================================
		// Content-Addressed Bounded LRU BVH Memos (16 entries each for 32-bit VAS)
		// =========================================================================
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

		// =========================================================================
		// Unified LE Backup & Copy-on-Write State
		// =========================================================================
		struct HairVertexBackup
		{
			std::string                                     shapeName;
			RE::NiRefPtr<RE::NiTriBasedGeom>                geomRef;
			RE::NiRefPtr<RE::NiGeometryData>                activeDataRef;
			RE::NiRefPtr<RE::NiGeometryData>                origSharedDataRef; // non-null if CoW-cloned
			RE::NiRefPtr<RE::BSFaceGenBaseMorphExtraData>   baseMorphRef;      // non-null if "FOD" extra data present
			std::uint16_t                                   vertexCount{ 0 };
			std::vector<RE::NiPoint3>                       originalPositions;
			std::vector<RE::NiPoint3>                       originalBaseMorphPositions;
			std::vector<RE::NiPoint3>                       deformedPositions;
			std::uint32_t                                   sentinelIndex{ 0 };
			bool                                            isDeformed{ false };
			bool                                            hasActiveDeformation{ false };
			bool                                            hadMorphBase{ false };
			bool                                            originalChanged{ false };
			HairBase::TakenFit<RE::NiPoint3>                takenFit;
			mutable volatile long                           reapplyCount{ 0 };
		};

		struct PartitionWeightBackup
		{
			RE::NiRefPtr<RE::NiSkinPartition> skinPartRef;
			RE::NiRefPtr<RE::NiGeometryData>  geomDataRef;
			std::uint32_t                     partIndex{ 0 };
			std::vector<float>                origWeights;
			std::vector<std::uint8_t>         origPalette;
			// Non-null when we appended headBoneGlobalIdx into a NiAllocate'd m_pusBones copy
			std::uint16_t*                    origBonesPtr{ nullptr };
			std::uint16_t*                    expandedBonesPtr{ nullptr };
			std::uint16_t                     origNumBones{ 0 };
		};

		struct PartitionIndexBackup
		{
			RE::NiRefPtr<RE::NiSkinPartition> skinPartRef;   // non-null for skinned partition
			RE::NiRefPtr<RE::NiGeometryData>  geomDataRef;
			std::uint32_t                     partIndex{ 0 };
			bool                              wasStrip{ false };
			// For list partitions or unskinned NiTriShapeData: exact original triList indices
			std::vector<std::uint16_t>        origTriList;
			// For strip partitions converted to list: original strip pointers & counts
			std::uint16_t*                    origStripTriListPtr{ nullptr };
			std::uint16_t*                    origStripLengthsPtr{ nullptr };
			std::uint16_t                     origNumStrips{ 0 };
			std::uint16_t                     origNumTriangles{ 0 };
			std::uint16_t*                    allocatedListPtr{ nullptr };
		};

		struct CoWSkinPartitionBackup
		{
			RE::NiRefPtr<RE::NiTriBasedGeom>  geomRef;
			RE::NiRefPtr<RE::NiSkinPartition> origSharedPartRef;
		};

		struct ActorSolverState
		{
			RE::BSFaceGenNiNode*                                               faceNode{ nullptr };
			std::unordered_map<const RE::NiTriBasedGeom*, HairVertexBackup>    vertexBackups;
			std::vector<PartitionWeightBackup>                                 weightBackups;
			std::vector<PartitionIndexBackup>                                  indexBackups;
			std::vector<CoWSkinPartitionBackup>                                cowSkinPartitions;
			std::uint64_t                                                      appliedFitInputs{ 0 };  // open-helmet fit currently on this hair
			bool                                                               hasActiveVertexDeformation{ false };
		};

		std::shared_mutex                                          g_cacheMutex;
		std::unordered_map<RE::FormID, ActorSolverState>           g_actorStates;
		std::unordered_map<const RE::BSFaceGenNiNode*, RE::FormID> g_activeFaceNodeToActor;
		std::unordered_map<const RE::NiGeometryData*, RE::FormID>  g_ownedGeomDataToActor;
		std::unordered_map<const RE::NiSkinPartition*, RE::FormID> g_ownedSkinPartToActor;
		std::atomic<std::uint32_t>                                 g_activeDeformationCount{ 0 };
		std::atomic<const RE::BSFaceGenNiNode*>                    g_singleActiveFaceNode{ nullptr };

		std::atomic<std::thread::id> g_mainThreadId{};
		std::atomic<std::uint32_t>   g_offMainThreadWarnings{ 0 };
		constexpr std::uint32_t      kMaxOffMainThreadWarnings = 20;

		void RefreshActiveFaceNodeIndexLocked()
		{
			g_activeFaceNodeToActor.clear();
			std::uint32_t        activeCount = 0;
			RE::BSFaceGenNiNode* singleNode = nullptr;

			for (auto& [actorID, state] : g_actorStates) {
				bool anyActive = false;
				for (const auto& [_, entry] : state.vertexBackups) {
					if (entry.hasActiveDeformation) {
						anyActive = true;
						break;
					}
				}
				state.hasActiveVertexDeformation = anyActive;
				if (anyActive && state.faceNode) {
					g_activeFaceNodeToActor.emplace(state.faceNode, actorID);
					singleNode = state.faceNode;
					++activeCount;
				}
			}

			g_singleActiveFaceNode.store(activeCount == 1 ? singleNode : nullptr, std::memory_order_release);
			g_activeDeformationCount.store(activeCount, std::memory_order_release);
		}

		// =========================================================================
		// Copy-on-Write Cloning Helpers (Guardrail #2: m_pkBuffData = nullptr on clones)
		// =========================================================================
		RE::NiGeometryData* CloneGeometryDataForCoW(const RE::NiGeometryData* a_src)
		{
			if (!a_src || a_src->m_usVertices == 0 || !a_src->m_pkVertex) {
				return nullptr;
			}
			const auto* rtti = a_src->GetRTTI();
			const bool  isTriShape = RE::IsNiKindOf(rtti, reinterpret_cast<const RE::NiRTTI*>(RE::NiRTTIAddr::NiTriShapeData));
			const bool  isTriStrips = !isTriShape && RE::IsNiKindOf(rtti, reinterpret_cast<const RE::NiRTTI*>(RE::NiRTTIAddr::NiTriStripsData));
			if (!isTriShape && !isTriStrips) {
				return nullptr;
			}

			const std::size_t objSize = isTriShape ? sizeof(RE::NiTriShapeData) : sizeof(RE::NiTriStripsData);
			auto*             raw = static_cast<std::uint8_t*>(RE::NiAllocate(objSize));
			if (!raw) {
				return nullptr;
			}
			std::memcpy(raw, a_src, objSize);

			auto* dst = reinterpret_cast<RE::NiGeometryData*>(raw);
			dst->m_refCount = 0;
			dst->m_pkBuffData = nullptr; // Guardrail #2: force independent DX9 buffer creation
			dst->m_spAdditionalGeomData = nullptr;

			const std::size_t vc = a_src->m_usVertices;
			dst->m_pkVertex = static_cast<RE::NiPoint3*>(RE::NiAllocate(vc * sizeof(RE::NiPoint3)));
			std::memcpy(dst->m_pkVertex, a_src->m_pkVertex, vc * sizeof(RE::NiPoint3));

			if (a_src->m_pkNormal) {
				const bool        hasNBT = (a_src->m_usDataFlags & (1u << 12)) != 0;
				const std::size_t normBytes = vc * sizeof(RE::NiPoint3) * (hasNBT ? 3u : 1u);
				dst->m_pkNormal = static_cast<RE::NiPoint3*>(RE::NiAllocate(normBytes));
				std::memcpy(dst->m_pkNormal, a_src->m_pkNormal, normBytes);
			}
			if (a_src->m_pkColor) {
				const std::size_t colBytes = vc * 16u; // NiColorA = 4 floats
				dst->m_pkColor = RE::NiAllocate(colBytes);
				std::memcpy(dst->m_pkColor, a_src->m_pkColor, colBytes);
			}
			if (a_src->m_pkTexture) {
				const std::size_t uvSets = (std::max)(std::size_t{ 1 }, static_cast<std::size_t>(a_src->m_usDataFlags & 0x3Fu));
				const std::size_t uvBytes = vc * 8u * uvSets; // NiPoint2 = 2 floats
				dst->m_pkTexture = RE::NiAllocate(uvBytes);
				std::memcpy(dst->m_pkTexture, a_src->m_pkTexture, uvBytes);
			}

			if (isTriShape) {
				const auto* srcTS = static_cast<const RE::NiTriShapeData*>(a_src);
				auto*       dstTS = static_cast<RE::NiTriShapeData*>(dst);
				if (srcTS->m_pusTriList && srcTS->m_uiTriListLength > 0) {
					const std::size_t bytes = static_cast<std::size_t>(srcTS->m_uiTriListLength) * sizeof(std::uint16_t);
					dstTS->m_pusTriList = static_cast<std::uint16_t*>(RE::NiAllocate(bytes));
					std::memcpy(dstTS->m_pusTriList, srcTS->m_pusTriList, bytes);
				}
			} else {
				const auto* srcST = static_cast<const RE::NiTriStripsData*>(a_src);
				auto*       dstST = static_cast<RE::NiTriStripsData*>(dst);
				if (srcST->m_usStrips > 0 && srcST->m_pusStripLengths) {
					const std::size_t lenBytes = static_cast<std::size_t>(srcST->m_usStrips) * sizeof(std::uint16_t);
					dstST->m_pusStripLengths = static_cast<std::uint16_t*>(RE::NiAllocate(lenBytes));
					std::memcpy(dstST->m_pusStripLengths, srcST->m_pusStripLengths, lenBytes);
					std::size_t totalIdx = 0;
					for (std::uint16_t s = 0; s < srcST->m_usStrips; ++s) {
						totalIdx += srcST->m_pusStripLengths[s];
					}
					if (srcST->m_pusStripLists && totalIdx > 0) {
						dstST->m_pusStripLists = static_cast<std::uint16_t*>(RE::NiAllocate(totalIdx * sizeof(std::uint16_t)));
						std::memcpy(dstST->m_pusStripLists, srcST->m_pusStripLists, totalIdx * sizeof(std::uint16_t));
					}
				}
			}

			dst->MarkMutableDirty(static_cast<std::uint16_t>(kDirtyVertexMask | kDirtyIndexMask));
			return dst;
		}

		RE::NiSkinPartition* CloneSkinPartitionForCoW(const RE::NiSkinPartition* a_src)
		{
			if (!a_src || a_src->m_uiPartitions == 0 || !a_src->m_pkPartitions) {
				return nullptr;
			}
			const std::uint32_t count = a_src->m_uiPartitions;
			auto*               dst = static_cast<RE::NiSkinPartition*>(RE::NiAllocate(sizeof(RE::NiSkinPartition)));
			if (!dst) {
				return nullptr;
			}
			dst->vtable = a_src->vtable;
			dst->m_refCount = 0;
			dst->m_uiPartitions = count;

			// Match MSVC vector deleting destructor (0x005EBEB0) 4-byte element-count cookie
			auto* rawParts = static_cast<std::uint8_t*>(RE::NiAllocate(sizeof(std::uint32_t) + count * sizeof(RE::NiSkinPartition::Partition)));
			*reinterpret_cast<std::uint32_t*>(rawParts) = count;
			dst->m_pkPartitions = reinterpret_cast<RE::NiSkinPartition::Partition*>(rawParts + sizeof(std::uint32_t));

			for (std::uint32_t p = 0; p < count; ++p) {
				const auto& sp = a_src->m_pkPartitions[p];
				auto&       dp = dst->m_pkPartitions[p];
				dp = sp;
				dp.m_pkBuffData = nullptr; // Guardrail #2: force independent DX9 buffer creation

				if (sp.m_pusBones && sp.m_usBones > 0) {
					const std::size_t bytes = static_cast<std::size_t>(sp.m_usBones) * sizeof(std::uint16_t);
					dp.m_pusBones = static_cast<std::uint16_t*>(RE::NiAllocate(bytes));
					std::memcpy(dp.m_pusBones, sp.m_pusBones, bytes);
				}
				if (sp.m_pfWeights && sp.m_usVertices > 0 && sp.m_usBonesPerVertex > 0) {
					const std::size_t bytes = static_cast<std::size_t>(sp.m_usVertices) * sp.m_usBonesPerVertex * sizeof(float);
					dp.m_pfWeights = static_cast<float*>(RE::NiAllocate(bytes));
					std::memcpy(dp.m_pfWeights, sp.m_pfWeights, bytes);
				}
				if (sp.m_pusVertexMap && sp.m_usVertices > 0) {
					const std::size_t bytes = static_cast<std::size_t>(sp.m_usVertices) * sizeof(std::uint16_t);
					dp.m_pusVertexMap = static_cast<std::uint16_t*>(RE::NiAllocate(bytes));
					std::memcpy(dp.m_pusVertexMap, sp.m_pusVertexMap, bytes);
				}
				if (sp.m_pucBonePalette && sp.m_usVertices > 0 && sp.m_usBonesPerVertex > 0) {
					const std::size_t bytes = static_cast<std::size_t>(sp.m_usVertices) * sp.m_usBonesPerVertex * sizeof(std::uint8_t);
					dp.m_pucBonePalette = static_cast<std::uint8_t*>(RE::NiAllocate(bytes));
					std::memcpy(dp.m_pucBonePalette, sp.m_pucBonePalette, bytes);
				}
				if (sp.m_pusStripLengths && sp.m_usStrips > 0) {
					const std::size_t bytes = static_cast<std::size_t>(sp.m_usStrips) * sizeof(std::uint16_t);
					dp.m_pusStripLengths = static_cast<std::uint16_t*>(RE::NiAllocate(bytes));
					std::memcpy(dp.m_pusStripLengths, sp.m_pusStripLengths, bytes);
				}
				if (sp.m_pusTriList) {
					const std::size_t idxCount = sp.m_usStrips > 0
						? (static_cast<std::size_t>(sp.m_usTriangles) + 2u * sp.m_usStrips)
						: (static_cast<std::size_t>(sp.m_usTriangles) * 3u);
					if (idxCount > 0) {
						const std::size_t bytes = idxCount * sizeof(std::uint16_t);
						dp.m_pusTriList = static_cast<std::uint16_t*>(RE::NiAllocate(bytes));
						std::memcpy(dp.m_pusTriList, sp.m_pusTriList, bytes);
					}
				}
			}
			return dst;
		}

		RE::NiSkinPartition* EnsureUniqueSkinPartitionLocked(
			RE::FormID          a_actorID,
			ActorSolverState&   a_state,
			RE::NiTriBasedGeom* a_geom)
		{
			if (!a_geom || !a_geom->m_spSkinInstance || !a_geom->m_spSkinInstance->m_spSkinPartition) {
				return nullptr;
			}
			auto* skinInst = a_geom->m_spSkinInstance;
			auto* curPart = skinInst->m_spSkinPartition;

			auto ownerIt = g_ownedSkinPartToActor.find(curPart);
			const bool ownedByOther = (ownerIt != g_ownedSkinPartToActor.end() && ownerIt->second != a_actorID);
			const bool alreadyOurs = (ownerIt != g_ownedSkinPartToActor.end() && ownerIt->second == a_actorID);

			if (!alreadyOurs && (curPart->m_refCount > 1 || ownedByOther)) {
				if (auto* cloned = CloneSkinPartitionForCoW(curPart)) {
					CoWSkinPartitionBackup rec;
					rec.geomRef.reset(a_geom);
					rec.origSharedPartRef.reset(curPart);
					a_state.cowSkinPartitions.push_back(std::move(rec));

					cloned->IncRef();
					skinInst->m_spSkinPartition = cloned;
					curPart->DecRef();
					curPart = cloned;
				}
			}
			g_ownedSkinPartToActor[curPart] = a_actorID;
			return curPart;
		}

		// =========================================================================
		// Restore Helpers
		// =========================================================================
		void RestoreActorWeightsLocked(RE::FormID a_actorID, ActorSolverState& a_state)
		{
			if (!a_state.weightBackups.empty()) {
				WarnIfOffMainThread("RestoreActorWeights", a_actorID);
			}
			for (auto& rec : a_state.weightBackups) {
				auto* sp = rec.skinPartRef.get();
				if (sp && sp->m_pkPartitions && rec.partIndex < sp->m_uiPartitions) {
					auto& part = sp->m_pkPartitions[rec.partIndex];
					if (part.m_pfWeights && !rec.origWeights.empty()) {
						const std::size_t expected = static_cast<std::size_t>(part.m_usVertices) * part.m_usBonesPerVertex;
						if (expected == rec.origWeights.size()) {
							std::memcpy(part.m_pfWeights, rec.origWeights.data(), expected * sizeof(float));
						}
					}
					if (part.m_pucBonePalette && !rec.origPalette.empty()) {
						const std::size_t expected = static_cast<std::size_t>(part.m_usVertices) * part.m_usBonesPerVertex;
						if (expected == rec.origPalette.size()) {
							std::memcpy(part.m_pucBonePalette, rec.origPalette.data(), expected * sizeof(std::uint8_t));
						}
					}
					if (rec.expandedBonesPtr && part.m_pusBones == rec.expandedBonesPtr) {
						part.m_pusBones = rec.origBonesPtr;
						part.m_usBones = rec.origNumBones;
						RE::NiFree(rec.expandedBonesPtr);
						rec.expandedBonesPtr = nullptr;
					}
					if (auto* gd = rec.geomDataRef.get()) {
						gd->MarkMutableDirty(kDirtyVertexMask);
					}
				} else if (rec.expandedBonesPtr) {
					// Partition was already detached/destroyed; do not double-free if partition owned it
					rec.expandedBonesPtr = nullptr;
				}
			}
			a_state.weightBackups.clear();
		}

		void RestoreActorIndicesLocked(RE::FormID a_actorID, ActorSolverState& a_state)
		{
			if (!a_state.indexBackups.empty()) {
				WarnIfOffMainThread("RestoreActorIndices", a_actorID);
			}
			for (auto& rec : a_state.indexBackups) {
				if (auto* sp = rec.skinPartRef.get()) {
					if (sp->m_pkPartitions && rec.partIndex < sp->m_uiPartitions) {
						auto& part = sp->m_pkPartitions[rec.partIndex];
						if (rec.wasStrip) {
							if (rec.allocatedListPtr && part.m_pusTriList == rec.allocatedListPtr) {
								part.m_pusTriList = rec.origStripTriListPtr;
								part.m_pusStripLengths = rec.origStripLengthsPtr;
								part.m_usStrips = rec.origNumStrips;
								part.m_usTriangles = rec.origNumTriangles;
								RE::NiFree(rec.allocatedListPtr);
								rec.allocatedListPtr = nullptr;
							}
						} else if (part.m_pusTriList && !rec.origTriList.empty()) {
							const std::size_t expected = static_cast<std::size_t>(part.m_usTriangles) * 3u;
							if (expected == rec.origTriList.size()) {
								std::memcpy(part.m_pusTriList, rec.origTriList.data(), expected * sizeof(std::uint16_t));
							}
						}
						if (auto* gd = rec.geomDataRef.get()) {
							gd->MarkMutableDirty(kDirtyIndexMask);
						}
					}
				} else if (auto* gd = rec.geomDataRef.get()) {
					if (!rec.wasStrip && !rec.origTriList.empty() &&
					    RE::IsNiKindOf(gd->GetRTTI(), reinterpret_cast<const RE::NiRTTI*>(RE::NiRTTIAddr::NiTriShapeData))) {
						auto* ts = static_cast<RE::NiTriShapeData*>(gd);
						if (ts->m_pusTriList && ts->m_uiTriListLength == rec.origTriList.size()) {
							std::memcpy(ts->m_pusTriList, rec.origTriList.data(), rec.origTriList.size() * sizeof(std::uint16_t));
							gd->MarkMutableDirty(kDirtyIndexMask);
						}
					}
				}
			}
			a_state.indexBackups.clear();
		}

		void RestoreCoWSkinPartitionsLocked(RE::FormID a_actorID, ActorSolverState& a_state)
		{
			for (auto& rec : a_state.cowSkinPartitions) {
				if (auto* geom = rec.geomRef.get(); geom && geom->m_spSkinInstance && rec.origSharedPartRef) {
					auto* cur = geom->m_spSkinInstance->m_spSkinPartition;
					if (cur && cur != rec.origSharedPartRef.get()) {
						auto it = g_ownedSkinPartToActor.find(cur);
						if (it != g_ownedSkinPartToActor.end() && it->second == a_actorID) {
							g_ownedSkinPartToActor.erase(it);
						}
						rec.origSharedPartRef->IncRef();
						geom->m_spSkinInstance->m_spSkinPartition = rec.origSharedPartRef.get();
						cur->DecRef();
					}
				}
			}
			a_state.cowSkinPartitions.clear();
			for (auto it = g_ownedSkinPartToActor.begin(); it != g_ownedSkinPartToActor.end();) {
				if (it->second == a_actorID) it = g_ownedSkinPartToActor.erase(it);
				else ++it;
			}
		}

		// =========================================================================
		// Scenegraph & Bone Helpers
		// =========================================================================
		bool IsAttachedUnderNode(const RE::NiNode* a_root, const RE::NiAVObject* a_target, int a_depth = 0) noexcept
		{
			if (!a_root || !a_target || a_depth > 6 || !a_root->m_children.m_data) {
				return false;
			}
			const std::uint16_t count = a_root->m_children.m_arrayBufLen;
			for (std::uint16_t i = 0; i < count; ++i) {
				auto* obj = a_root->m_children.m_data[i];
				if (!obj) continue;
				if (obj == a_target) return true;
				if (auto* childNode = RE::AsNiNode(obj)) {
					if (IsAttachedUnderNode(childNode, a_target, a_depth + 1)) return true;
				}
			}
			return false;
		}

		bool FindHeadBoneSkinToBone(RE::NiTriBasedGeom* a_geom, RE::NiTransform& a_outSkinToBone, std::uint32_t* a_outIndex = nullptr)
		{
			if (!a_geom || !a_geom->m_spSkinInstance) {
				return false;
			}
			const auto* skinInst = a_geom->m_spSkinInstance;
			const auto* skinData = skinInst->m_spSkinData;
			if (!skinData || !skinInst->m_ppkBones || !skinData->m_pkBoneData) {
				return false;
			}
			const std::uint32_t boneCount = skinData->m_uiBones;
			if (boneCount == 0 || boneCount >= 1024) {
				return false;
			}
			for (std::uint32_t i = 0; i < boneCount; ++i) {
				const auto* bone = skinInst->m_ppkBones[i];
				if (bone && std::strcmp(RE::GetNiName(bone), "NPC Head [Head]") == 0) {
					a_outSkinToBone = skinData->m_pkBoneData[i].m_kSkinToBone;
					if (a_outIndex) *a_outIndex = i;
					return true;
				}
			}
			return false;
		}

		bool IsPhysicsBoneName(std::string_view a_name)
		{
			if (a_name.empty()) return false;
			if (ContainsCaseInsensitive(a_name, "hdt")) return true;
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

		// =========================================================================
		// Triangle Unrolling (NiTriShapeData + NiTriStripsData + Skinned Partitions)
		// =========================================================================
		void UnrollStripsToGlobalTriangles(
			const std::uint16_t*       a_stripIndices,
			const std::uint16_t*       a_stripLengths,
			std::uint16_t              a_numStrips,
			const std::uint16_t*       a_vertexMap,
			std::uint16_t              a_partVerts,
			std::uint32_t              a_totalVerts,
			std::vector<std::uint16_t>& a_outTriIndices)
		{
			if (!a_stripIndices || !a_stripLengths || a_numStrips == 0 || a_totalVerts == 0) {
				return;
			}
			std::size_t offset = 0;
			for (std::uint16_t s = 0; s < a_numStrips; ++s) {
				const std::uint16_t len = a_stripLengths[s];
				for (std::uint16_t i = 0; i + 2 < len; ++i) {
					const std::uint16_t r0 = a_stripIndices[offset + i];
					const std::uint16_t r1 = (i & 1u) ? a_stripIndices[offset + i + 2] : a_stripIndices[offset + i + 1];
					const std::uint16_t r2 = (i & 1u) ? a_stripIndices[offset + i + 1] : a_stripIndices[offset + i + 2];
					if (r0 == r1 || r1 == r2 || r0 == r2) continue;

					const bool mapLocal = (a_vertexMap != nullptr && a_partVerts > 0 && r0 < a_partVerts && r1 < a_partVerts && r2 < a_partVerts);
					const std::uint16_t i0 = mapLocal ? a_vertexMap[r0] : r0;
					const std::uint16_t i1 = mapLocal ? a_vertexMap[r1] : r1;
					const std::uint16_t i2 = mapLocal ? a_vertexMap[r2] : r2;
					if (i0 >= a_totalVerts || i1 >= a_totalVerts || i2 >= a_totalVerts) continue;
					if (i0 == i1 || i1 == i2 || i0 == i2) continue;

					a_outTriIndices.push_back(i0);
					a_outTriIndices.push_back(i1);
					a_outTriIndices.push_back(i2);
				}
				offset += len;
			}
		}

		std::vector<std::uint16_t> CollectShapeTriangleIndices(RE::NiTriBasedGeom* a_geom, std::uint32_t a_vertCount)
		{
			std::vector<std::uint16_t> triIndices;
			if (!a_geom || !a_geom->m_spModelData || a_vertCount == 0) {
				return triIndices;
			}
			const auto* gd = a_geom->m_spModelData;
			const auto* skinInst = a_geom->m_spSkinInstance;
			const auto* skinPart = skinInst ? skinInst->m_spSkinPartition : nullptr;
			if (skinPart && skinPart->m_pkPartitions && skinPart->m_uiPartitions > 0) {
				const std::uint32_t numParts = (std::min)(skinPart->m_uiPartitions, 256u);
				for (std::uint32_t p = 0; p < numParts; ++p) {
					const auto& part = skinPart->m_pkPartitions[p];
					if (!part.m_pusTriList) continue;
					if (part.m_usStrips > 0 && part.m_pusStripLengths) {
						UnrollStripsToGlobalTriangles(
							part.m_pusTriList, part.m_pusStripLengths, part.m_usStrips,
							part.m_pusVertexMap, part.m_usVertices, a_vertCount, triIndices);
					} else if (part.m_usTriangles > 0) {
						const std::uint32_t idxCount = static_cast<std::uint32_t>(part.m_usTriangles) * 3u;
						bool                isLocal = (part.m_pusVertexMap != nullptr && part.m_usVertices > 0);
						if (isLocal) {
							for (std::uint32_t k = 0; k < idxCount; ++k) {
								if (part.m_pusTriList[k] >= part.m_usVertices) {
									isLocal = false;
									break;
								}
							}
						}
						triIndices.reserve(triIndices.size() + idxCount);
						for (std::uint32_t k = 0; k < idxCount; ++k) {
							const std::uint16_t idx = isLocal ? part.m_pusVertexMap[part.m_pusTriList[k]] : part.m_pusTriList[k];
							triIndices.push_back(idx);
						}
					}
				}
			} else {
				const auto* rtti = gd->GetRTTI();
				if (RE::IsNiKindOf(rtti, reinterpret_cast<const RE::NiRTTI*>(RE::NiRTTIAddr::NiTriShapeData))) {
					const auto* ts = static_cast<const RE::NiTriShapeData*>(gd);
					if (ts->m_pusTriList && ts->m_uiTriListLength >= 3) {
						triIndices.assign(ts->m_pusTriList, ts->m_pusTriList + ts->m_uiTriListLength);
					}
				} else if (RE::IsNiKindOf(rtti, reinterpret_cast<const RE::NiRTTI*>(RE::NiRTTIAddr::NiTriStripsData))) {
					const auto* st = static_cast<const RE::NiTriStripsData*>(gd);
					if (st->m_pusStripLists && st->m_pusStripLengths && st->m_usStrips > 0) {
						UnrollStripsToGlobalTriangles(
							st->m_pusStripLists, st->m_pusStripLengths, st->m_usStrips,
							nullptr, 0, a_vertCount, triIndices);
					}
				}
			}
			return triIndices;
		}

		void ExtractGeometryTrianglesInHeadSpace(
			RE::NiTriBasedGeom*    a_geom,
			const RE::NiTransform& a_skinToHeadBone,
			bool                   a_filterBodySlotTriangles,
			std::vector<Triangle>& a_outTris,
			AABB&                  a_outAABB,
			const RE::NiPoint3*    a_overrideVerts = nullptr)
		{
			if (!a_geom || !a_geom->m_spModelData || !a_geom->m_spModelData->m_pkVertex) {
				return;
			}
			const auto*         gd = a_geom->m_spModelData;
			const std::uint32_t vertCount = gd->m_usVertices;
			if (vertCount == 0) return;

			const RE::NiPoint3* const srcVerts = a_overrideVerts ? a_overrideVerts : gd->m_pkVertex;
			std::vector<RE::NiPoint3> headVerts(vertCount);
			std::vector<bool>         validVert(vertCount, false);
			for (std::uint32_t v = 0; v < vertCount; ++v) {
				const RE::NiPoint3& p = srcVerts[v];
				if (std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z)) {
					headVerts[v] = a_skinToHeadBone * p;
					validVert[v] = true;
				}
			}

			const std::vector<std::uint16_t> triIndices = CollectShapeTriangleIndices(a_geom, vertCount);

			const std::size_t triCount = triIndices.size() / 3u;
			for (std::size_t t = 0; t < triCount; ++t) {
				const std::uint16_t i0 = triIndices[t * 3 + 0];
				const std::uint16_t i1 = triIndices[t * 3 + 1];
				const std::uint16_t i2 = triIndices[t * 3 + 2];
				if (i0 >= vertCount || i1 >= vertCount || i2 >= vertCount) continue;
				if (!validVert[i0] || !validVert[i1] || !validVert[i2]) continue;

				const auto& p0 = headVerts[i0];
				const auto& p1 = headVerts[i1];
				const auto& p2 = headVerts[i2];
				if (a_filterBodySlotTriangles && p0.z < -24.0f && p1.z < -24.0f && p2.z < -24.0f) continue;
				if (RE::SqrLength(RE::Cross(p1 - p0, p2 - p0)) < 1e-10f) continue;

				Triangle tri;
				tri.v0 = p0;
				tri.v1 = p1;
				tri.v2 = p2;
				tri.centroid = {
					(p0.x + p1.x + p2.x) * (1.0f / 3.0f),
					(p0.y + p1.y + p2.y) * (1.0f / 3.0f),
					(p0.z + p1.z + p2.z) * (1.0f / 3.0f)
				};
				tri.bounds.Expand(p0);
				tri.bounds.Expand(p1);
				tri.bounds.Expand(p2);
				a_outAABB.Expand(tri.bounds);
				a_outTris.push_back(tri);
			}
		}

		std::vector<Triangle> ExtractHelmetTrianglesInHeadSpace(
			RE::Actor*         a_actor,
			RE::TESObjectARMO* a_openHeadgear,
			bool               a_filterBodySlotTriangles,
			AABB&              a_outAABB,
			bool&              a_outReshaped)
		{
			a_outReshaped = false;
			std::vector<Triangle> tris;
			if (!a_actor || !a_openHeadgear) return tris;
			auto* biped = RE::ActorGetBiped(a_actor, false);
			if (!biped) return tris;

			std::unordered_set<const RE::NiAVObject*> seenClones;
			for (std::uint32_t i = 0; i < RE::BipedAnim::kEditorTotal; ++i) {
				const auto& bipObj = biped->objects[i];
				if (bipObj.item != a_openHeadgear || !bipObj.partClone) continue;
				auto* clone = bipObj.partClone.get();
				if (!seenClones.insert(clone).second) continue;

				RE::TraverseScenegraphGeometries(clone, [&](RE::NiTriBasedGeom* a_geom) {
					if (!a_geom || RE::GetAppCulled(a_geom) || !a_geom->m_spModelData) return;
					RE::NiTransform skinToHeadBone;
					if (!FindHeadBoneSkinToBone(a_geom, skinToHeadBone)) return;

					// Detect in-place mesh edits where vertices were added to NiGeometryData beyond partition sums.
					if (const auto* skinInst = a_geom->m_spSkinInstance; skinInst && skinInst->m_spSkinPartition && skinInst->m_spSkinPartition->m_pkPartitions) {
						const auto* skinPart = skinInst->m_spSkinPartition;
						std::uint32_t partitionVerts = 0;
						const std::uint32_t numParts = (std::min)(skinPart->m_uiPartitions, 256u);
						for (std::uint32_t p = 0; p < numParts; ++p) {
							partitionVerts += skinPart->m_pkPartitions[p].m_usVertices;
						}
						a_outReshaped = a_outReshaped || (a_geom->m_spModelData->m_usVertices > partitionVerts);
					}

					ExtractGeometryTrianglesInHeadSpace(a_geom, skinToHeadBone, a_filterBodySlotTriangles, tris, a_outAABB);
				});
			}
			return tris;
		}

		bool HidesHead(RE::Actor* a_actor, const RE::TESObjectARMO* a_headgear)
		{
			if (!a_actor || !a_headgear) return false;
			const auto* biped = RE::ActorGetBiped(a_actor, false);
			return biped && biped->objects[0].item == a_headgear;
		}

		bool IsArmorDestructionLoaded()
		{
			static const bool loaded = ::GetModuleHandleW(L"ProceduralArmorDestruction.dll") != nullptr;
			return loaded;
		}

		bool IsHairPositionerLoaded()
		{
			static const bool loaded = ::GetModuleHandleW(L"HairPositioner.dll") != nullptr;
			return loaded;
		}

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
			a_outHeadTriCount = 0;
			a_outHeadHash = 0;
			static const auto kEmptyHeadBVH = std::make_shared<const HelmetBVH>();
			a_outHeadBVH = kEmptyHeadBVH;

			RE::NiTriBasedGeom* headGeom = nullptr;

			if (a_actor && a_faceNode) {
				if (auto* npc = a_actor->GetActorBase()) {
					std::uint8_t numParts = 0;
					if (auto** parts = RE::GetNPCHeadParts(npc, numParts)) {
						for (std::uint8_t i = 0; i < numParts; ++i) {
							auto* part = parts[i];
							if (part && part->type == RE::BGSHeadPart::kFace && !part->partName.empty()) {
								if (auto* obj = RE::FindNiObjectByName(a_faceNode, part->partName.c_str())) {
									headGeom = RE::AsTriBasedGeom(obj);
									if (headGeom) break;
								}
							}
						}
					}
				}

				if (!headGeom) {
					RE::TraverseScenegraphGeometries(a_faceNode, [&](RE::NiTriBasedGeom* a_g) {
						if (!headGeom && ContainsCaseInsensitive(SafeStr(RE::GetNiName(a_g)), "Head")) {
							headGeom = a_g;
						}
					});
				}
			}

			if (headGeom && headGeom->m_spModelData && headGeom->m_spModelData->m_pkVertex) {
				RE::NiTransform skinToHeadBone;
				if (FindHeadBoneSkinToBone(headGeom, skinToHeadBone)) {
					const auto*         gd = headGeom->m_spModelData;
					const std::uint32_t vertCount = gd->m_usVertices;
					const RE::NiPoint3* basePos = nullptr;

					// Fit against the neutral FaceGen base mesh when available and validated against the live mesh,
					// so facial expressions do not perturb the head geometry or invalidate the fit cache.
					if (auto* baseMorph = RE::FindFaceGenBaseMorphExtraData(headGeom);
					    baseMorph && baseMorph->vertexData && baseMorph->vertexCount == vertCount && vertCount > 0) {
						constexpr float kSameVertexSq = 0.01f * 0.01f;
						std::uint32_t   baseMatched = 0;
						for (std::uint32_t i = 0; i < vertCount; ++i) {
							const float dx = baseMorph->vertexData[i].x - gd->m_pkVertex[i].x;
							const float dy = baseMorph->vertexData[i].y - gd->m_pkVertex[i].y;
							const float dz = baseMorph->vertexData[i].z - gd->m_pkVertex[i].z;
							baseMatched += (dx * dx + dy * dy + dz * dz) <= kSameVertexSq;
						}
						if (baseMatched * 5u >= vertCount) {
							basePos = baseMorph->vertexData;
						}
					}

					std::vector<Triangle> headTris;
					AABB                  headAABB;
					ExtractGeometryTrianglesInHeadSpace(headGeom, skinToHeadBone, false, headTris, headAABB, basePos);
					a_outHeadTriCount = headTris.size();
					if (!headTris.empty()) {
						a_outHeadHash = FitHasher().Vector(headTris).Finish();
						a_outHeadBVH = FindOrBuildBVH(g_headBVHMemo, a_outHeadHash, std::move(headTris), a_cacheStats);
					}
					if (headAABB.IsValid()) {
						if (a_outHeadAABB) {
							*a_outHeadAABB = headAABB;
						}
						return {
							0.5f * (headAABB.min.x + headAABB.max.x),
							0.5f * (headAABB.min.y + headAABB.max.y),
							headAABB.min.z + 0.55f * (headAABB.max.z - headAABB.min.z)
						};
					}
				}
			}

			return a_helmetAABB.IsValid() ? a_helmetAABB.Centroid() : RE::NiPoint3{ 0.0f, 0.0f, 0.0f };
		}

		// =========================================================================
		// Cover Grid, Ear-Opening Closure, Rim Profile & Vertex Push (100% Upstream Math)
		// =========================================================================
		struct AzimuthalRimProfile
		{
			static constexpr std::size_t kBins = 180;
			std::array<float, kBins>     rimZ{};
			std::array<float, kBins>     rimT{};
			std::array<bool, kBins>      hasRim{};
			bool                         valid{ false };
			bool                         hood{ false };
		};

		std::size_t AzimuthToBin(float a_dx, float a_dy) noexcept
		{
			constexpr float kTwoPi = 6.28318530717958647692f;
			float           angle = std::atan2(a_dy, a_dx);
			if (angle < 0.0f) angle += kTwoPi;
			auto bin = static_cast<std::size_t>(angle * (static_cast<float>(AzimuthalRimProfile::kBins) / kTwoPi));
			if (bin >= AzimuthalRimProfile::kBins) bin = AzimuthalRimProfile::kBins - 1;
			return bin;
		}

		struct HelmetCoverGrid
		{
			static constexpr std::size_t kBins = AzimuthalRimProfile::kBins;
			static constexpr std::size_t kCylinderRows = 28;
			static constexpr std::size_t kSphereRows = 24;
			static constexpr std::size_t kCrownRows = 35;
			static constexpr float       kSphereStep = 2.5f * 0.01745329251994329577f;
			static constexpr float       kTwoPi = 6.28318530717958647692f;

			enum class Cell : std::uint8_t
			{
				kOpen,
				kShell,
				kClosedOpening
			};

			std::size_t               cylinderRows{ 0 };
			std::size_t               rows{ 0 };
			float                     zMin{ 0.0f };
			float                     zStep{ 0.0f };
			std::vector<Cell>         cells;
			std::vector<float>        t;
			std::uint32_t             closedGaps{ 0 };
			std::uint32_t             closedCells{ 0 };
			std::vector<std::uint8_t> enclosed;

			[[nodiscard]] std::size_t SphereBaseRow() const noexcept { return cylinderRows > 0 ? cylinderRows - 1 : 0; }
			[[nodiscard]] std::size_t Index(std::size_t a_row, std::size_t a_bin) const noexcept { return a_row * kBins + a_bin; }

			void CellRay(std::size_t a_row, std::size_t a_bin, const RE::NiPoint3& a_origin, RE::NiPoint3& a_outOrig, RE::NiPoint3& a_outDir) const noexcept
			{
				const float angle = (static_cast<float>(a_bin) + 0.5f) * (kTwoPi / static_cast<float>(kBins));
				if (a_row < cylinderRows) {
					a_outOrig = { a_origin.x, a_origin.y, zMin + static_cast<float>(a_row) * zStep };
					a_outDir = { std::cos(angle), std::sin(angle), 0.0f };
				} else {
					const float elev = static_cast<float>(a_row - SphereBaseRow()) * kSphereStep;
					a_outOrig = a_origin;
					a_outDir = { std::cos(angle) * std::cos(elev), std::sin(angle) * std::cos(elev), std::sin(elev) };
				}
			}

			[[nodiscard]] bool FractionalRow(const RE::NiPoint3& a_vHead, const RE::NiPoint3& a_origin, float& a_outRow) const noexcept
			{
				if (rows == 0) return false;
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

			[[nodiscard]] bool IsSet(const std::vector<std::uint8_t>& a_flags, const RE::NiPoint3& a_vHead, const RE::NiPoint3& a_origin) const noexcept
			{
				float fr = 0.0f;
				return a_flags.size() == cells.size() && FractionalRow(a_vHead, a_origin, fr) &&
				       a_flags[Index(static_cast<std::size_t>(fr + 0.5f), AzimuthToBin(a_vHead.x - a_origin.x, a_vHead.y - a_origin.y))] != 0;
			}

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
				const float       fb = angle * (static_cast<float>(kBins) / kTwoPi) - 0.5f + static_cast<float>(kBins);
				const auto        b = static_cast<std::size_t>(fb);
				const auto        r = static_cast<std::size_t>(fr);
				const float       wb = fb - static_cast<float>(b);
				const float       wr = fr - static_cast<float>(r);
				const std::size_t above = (std::min)(r + 1, rows - 1);
				return (1.0f - wr) * ((1.0f - wb) * a_values[Index(r, b % kBins)] + wb * a_values[Index(r, (b + 1) % kBins)]) +
				       wr * ((1.0f - wb) * a_values[Index(above, b % kBins)] + wb * a_values[Index(above, (b + 1) % kBins)]);
			}

			[[nodiscard]] bool LookupClosedOpening(const RE::NiPoint3& a_vHead, const RE::NiPoint3& a_origin, float& a_outT) const noexcept
			{
				if (closedCells == 0) return false;
				float fr = 0.0f;
				if (!FractionalRow(a_vHead, a_origin, fr)) return false;
				const float dx = a_vHead.x - a_origin.x;
				const float dy = a_vHead.y - a_origin.y;
				if (dx * dx + dy * dy < 1e-8f) return false;

				float angle = std::atan2(dy, dx);
				if (angle < 0.0f) angle += kTwoPi;
				const float       fb = angle * (static_cast<float>(kBins) / kTwoPi) - 0.5f;
				const float       fbFloor = std::floor(fb);
				const float       wb = fb - fbFloor;
				const auto        binCount = static_cast<std::int64_t>(kBins);
				const auto        b0 = static_cast<std::size_t>(((static_cast<std::int64_t>(fbFloor) % binCount) + binCount) % binCount);
				const std::size_t b1 = (b0 + 1) % kBins;
				const auto        r0 = static_cast<std::size_t>(fr);
				const std::size_t r1 = (std::min)(r0 + 1, rows - 1);
				const float       wr = fr - static_cast<float>(r0);

				float      sumW = 0.0f, sumT = 0.0f, closedT = 0.0f;
				bool       anyClosed = false;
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
				if (!anyClosed) return false;
				a_outT = sumW > 1e-4f ? sumT / sumW : closedT;
				return true;
			}
		};

		HelmetCoverGrid SampleHelmetCoverGrid(
			const HelmetBVH&    a_helmetBVH,
			const RE::NiPoint3& a_origin,
			const AABB&         a_helmetAABB,
			std::size_t         a_sphereRows)
		{
			HelmetCoverGrid grid;
			if (a_helmetBVH.Empty() || !a_helmetAABB.IsValid()) return grid;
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
					RE::NiPoint3 rayOrig{}, dir{};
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

		constexpr std::size_t kMaxEarOpeningBins = 30;
		constexpr float       kEarOpeningMargin = 0.1f;
		constexpr float       kEarOpeningLateralCos = 0.64f;
		constexpr float       kEarOpeningHeadClearance = 0.5f;

		void CloseEarOpenings(HelmetCoverGrid& a_grid, const HelmetBVH& a_headBVH, const RE::NiPoint3& a_origin)
		{
			using Cell = HelmetCoverGrid::Cell;
			constexpr std::size_t kBins = HelmetCoverGrid::kBins;
			if (a_grid.rows == 0 || a_headBVH.Empty()) return;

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
				while (start < kBins && !isShell(start)) ++start;
				if (start == kBins) continue;

				for (std::size_t k = 1; k < kBins;) {
					if (isShell(start + k)) {
						++k;
						continue;
					}
					std::size_t len = 0;
					while (k + len < kBins && !isShell(start + k + len)) ++len;
					const std::size_t first = (start + k) % kBins;
					k += len;
					if (len > kMaxEarOpeningBins) continue;

					const float centre = (static_cast<float>(first) + 0.5f * static_cast<float>(len)) *
					                     (HelmetCoverGrid::kTwoPi / static_cast<float>(kBins));
					if (std::abs(std::cos(centre)) < kEarOpeningLateralCos) continue;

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

						RE::NiPoint3 rayOrig{}, dir{};
						a_grid.CellRay(r, b, a_origin, rayOrig, dir);
						float tHead = 0.0f;
						if (a_headBVH.IntersectFarthest(rayOrig, dir, kMinHitDist, 64.0f, tHead) &&
						    fillT[i] < tHead + kEarOpeningHeadClearance) {
							closable = false;
						}
					}
					if (!closable) continue;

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
			if (!profile.valid) return profile;

			auto smoothZ = profile.rimZ;
			auto smoothT = profile.rimT;
			for (std::size_t b = 0; b < AzimuthalRimProfile::kBins; ++b) {
				if (!profile.hasRim[b]) continue;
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

		constexpr float kBrokenSideDifference = 0.4f;
		constexpr float kBrokenEdgeSlope = 0.8f;
		constexpr float kBrokenEdgeLayer = 0.6f;
		constexpr float kBrokenEdgeHeadRoom = 0.35f;
		constexpr float kBrokenEdgeLap = 0.4f;
		constexpr float kBreakHalfWidth = 3.0f;
		constexpr float kMinHoleArea = 1.0f;

		struct BrokenShellEdge
		{
			struct Sample
			{
				RE::NiPoint3 pos{};
				float        t{ 0.0f };
			};
			std::vector<Sample> samples;

			[[nodiscard]] float Limit(const RE::NiPoint3& a_rayOrigin, const RE::NiPoint3& a_dir, float a_margin) const noexcept
			{
				float limit = (std::numeric_limits<float>::max)();
				for (const auto& s : samples) {
					const float away = RE::Length((a_rayOrigin + a_dir * s.t) - s.pos);
					limit = (std::min)(limit, s.t - a_margin + kBrokenEdgeSlope * away);
				}
				return limit;
			}

			[[nodiscard]] float Distance(const RE::NiPoint3& a_p) const noexcept
			{
				float best = (std::numeric_limits<float>::max)();
				for (const auto& s : samples) {
					best = (std::min)(best, RE::SqrLength(s.pos - a_p));
				}
				return std::sqrt(best);
			}
		};

		constexpr float kUnderSkin = 0.08f;
		constexpr float kLiningRoom = 0.40f;

		bool IsLiningUnderSkin(
			const HelmetBVH&    a_helmetBVH,
			const RE::NiPoint3& a_rayOrigin,
			const RE::NiPoint3& a_dir,
			float               a_skinT,
			bool                a_hood,
			float&              a_outOuterT) noexcept
		{
			return a_helmetBVH.IntersectClosest(a_rayOrigin, a_dir, a_skinT + (a_hood ? 0.0f : kUnderSkin), 64.0f, a_outOuterT) &&
			       a_outOuterT > a_skinT + kLiningRoom;
		}

		bool IsSkinOutside(const HelmetBVH& a_helmetBVH, const RE::NiPoint3& a_rayOrigin, const RE::NiPoint3& a_dir, float a_skinT) noexcept
		{
			float over = 0.0f;
			return !a_helmetBVH.IntersectClosest(a_rayOrigin, a_dir, a_skinT, 64.0f, over);
		}

		float PressBelow(float a_dist, float a_from, float a_limit) noexcept
		{
			const float room = a_limit - a_from;
			return a_dist <= a_from ? a_dist : a_from + room * (1.0f - std::exp((a_from - a_dist) / room));
		}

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
					const RE::NiPoint3 dir{ cosA * cosE, sinA * cosE, sinE };
					total[side] += cosE;
					open[side] += a_helmetBVH.IntersectClosest(a_origin, dir, kMinHitDist, 64.0f, hitT) ? 0.0f : cosE;
				}
			}
			return std::abs(open[0] / total[0] - open[1] / total[1]) > kBrokenSideDifference;
		}

		struct CutShell
		{
			HelmetBVH bvh;
			float     holeArea{ 0.0f };
		};

		constexpr float kCutPieceSize = 0.5f;
		constexpr float kOuterMetalReach = 3.0f;

		CutShell CutSunkenMetal(const HelmetBVH& a_helmetBVH, const HelmetBVH& a_headBVH, const RE::NiPoint3& a_origin)
		{
			struct Corner
			{
				RE::NiPoint3 pos{};
				float        depth{ 0.0f };
			};
			const auto rayTo = [&](const RE::NiPoint3& a_p, RE::NiPoint3& a_outOrigin, RE::NiPoint3& a_outDir) {
				a_outOrigin = RE::NiPoint3{ a_origin.x, a_origin.y, (std::min)(a_origin.z, a_p.z) };
				const RE::NiPoint3 vec = a_p - a_outOrigin;
				const float        dist = RE::Length(vec);
				a_outDir = vec * (1.0f / (std::max)(dist, kMinRayDist));
				return dist;
			};
			const auto cornerAt = [&](const RE::NiPoint3& a_p) {
				RE::NiPoint3 rayOrigin{}, dir{};
				const float  dist = rayTo(a_p, rayOrigin, dir);
				float        skin = 0.0f;
				if (dist < kMinRayDist) {
					return Corner{ a_p, kMinRayDist };
				}
				return Corner{ a_p, a_headBVH.IntersectFarthest(rayOrigin, dir, kMinHitDist, 64.0f, skin) ? skin - dist : -dist };
			};
			std::unordered_map<std::uint64_t, float> depths;
			const auto                               sharedCornerAt = [&](const RE::NiPoint3& a_p) {
				const auto [it, isNew] = depths.try_emplace(FitHasher().Value(a_p).Finish(), 0.0f);
				if (isNew) {
					it->second = cornerAt(a_p).depth;
				}
				return Corner{ a_p, it->second };
			};
			const auto holeAreaOf = [&](const Corner& a_a, const Corner& a_b, const Corner& a_c) {
				const RE::NiPoint3 normal = RE::Cross(a_b.pos - a_a.pos, a_c.pos - a_a.pos);
				RE::NiPoint3       rayOrigin{}, dir{};
				const float        dist = rayTo((a_a.pos + a_b.pos + a_c.pos) * (1.0f / 3.0f), rayOrigin, dir);
				const float        skin = dist + (a_a.depth + a_b.depth + a_c.depth) / 3.0f;
				float              hitT = 0.0f;
				if (RE::Dot(normal, dir) <= 0.0f ||
				    a_helmetBVH.IntersectClosest(rayOrigin, dir, (std::max)(skin, kMinHitDist), skin + kOuterMetalReach, hitT)) {
					return 0.0f;
				}
				return 0.5f * RE::Length(normal);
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
					const float ab = RE::Length(p.b.pos - p.a.pos);
					const float bc = RE::Length(p.c.pos - p.b.pos);
					const float ca = RE::Length(p.a.pos - p.c.pos);
					const float size = (std::max)({ ab, bc, ca });
					const float shallowest = (std::min)({ p.a.depth, p.b.depth, p.c.depth });
					const float deepest = (std::max)({ p.a.depth, p.b.depth, p.c.depth });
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
					t.centroid = (t.v0 + t.v1 + t.v2) * (1.0f / 3.0f);
					t.bounds.Expand(t.v0);
					t.bounds.Expand(t.v1);
					t.bounds.Expand(t.v2);
					tris.push_back(t);
				}
			}
			out.bvh.Build(std::move(tris));
			return out;
		}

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

			constexpr std::size_t    kFirstCrownRow = 8;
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
				if (row > 0) visit(cell - kBins);
				if (row + 1 < grid.rows) visit(cell + kBins);
			}

			const auto isSunken = [&](std::size_t a_cell) {
				return grid.cells[a_cell] == Cell::kOpen && whole.cells[a_cell] != Cell::kOpen;
			};
			for (std::size_t r = 0; r < grid.rows; ++r) {
				for (std::size_t b = 0; b < kBins; ++b) {
					const std::size_t cell = grid.Index(r, b);
					if (grid.cells[cell] == Cell::kOpen) continue;
					const std::size_t next = grid.Index(r, (b + 1) % kBins);
					const std::size_t previous = grid.Index(r, (b + kBins - 1) % kBins);
					const bool        hasAbove = r + 1 < grid.rows;
					RE::NiPoint3      rayOrig{}, dir{};
					grid.CellRay(r, b, a_origin, rayOrig, dir);
					const float        t = grid.t[cell];
					const RE::NiPoint3 pos = rayOrig + dir * t;
					const bool atHole = isSunken(next) || isSunken(previous) || (hasAbove && isSunken(cell + kBins)) || (r > 0 && isSunken(cell - kBins));
					const bool atBreak = std::abs(pos.x) < kBreakHalfWidth && (lost[next] || lost[previous] || (hasAbove && lost[cell + kBins]));
					if (atHole || atBreak) {
						edge.samples.push_back({ pos, t });
					}
				}
			}
			return edge;
		}

		constexpr float       kOpeningRise = 0.25f;
		constexpr float       kOpeningMetalGap = 0.08f;
		constexpr float       kOpeningFaceGap = 0.15f;
		constexpr float       kOrnamentGap = 1.5f;
		constexpr std::size_t kOrnamentWallReach = 4;
		constexpr std::size_t kOrnamentReach = 6;
		constexpr float       kFaceBridge = 3.5f;
		constexpr float       kEyeBulge = 0.3f;

		struct OpeningEdge
		{
			std::vector<BrokenShellEdge::Sample> samples;
			float                                nearest{ 0.0f };
			std::vector<float>                   faceT;
			std::vector<std::uint8_t>            enclosed;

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
				float metal = (std::numeric_limits<float>::max)();
				for (const auto& s : samples) {
					metal = (std::min)(metal, s.t + kOpeningRise * RE::SqrLength((a_rayOrigin + a_dir * s.t) - s.pos));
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
				if (r > 0) a_fn(a_cell - kBins);
				if (r + 1 < a_grid.rows) a_fn(a_cell + kBins);
			};

			std::vector<std::uint8_t> open(cellCount, 0);
			std::vector<std::size_t>  reached;
			for (std::size_t i = 0; i < cellCount; ++i) {
				if (a_whole.cells[i] == Cell::kOpen && a_grid.cells[i] != Cell::kClosedOpening) {
					open[i] = 1;
					reached.push_back(i);
				}
			}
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
				if (open[cell] || a_grid.cells[cell] != Cell::kShell) continue;
				const std::size_t r = cell / kBins;
				const std::size_t b = cell % kBins;
				RE::NiPoint3      rayOrig{}, dir{};
				a_grid.CellRay(r, b, a_origin, rayOrig, dir);
				const bool         aboveOrigin = r > a_grid.SphereBaseRow();
				const RE::NiPoint3 pos = rayOrig + dir * a_grid.t[cell];
				float              skinT = 0.0f;
				if (!a_headBVH.Empty() && a_headBVH.IntersectFarthest(rayOrig, dir, kMinHitDist, 64.0f, skinT) && a_grid.t[cell] < skinT) {
					continue;
				}
				if (a_lostOneSide && std::abs(pos.x) < kBreakHalfWidth) {
					continue;
				}
				const bool atSide = open[a_grid.Index(r, (b + 1) % kBins)] || open[a_grid.Index(r, (b + kBins - 1) % kBins)];
				const bool overOpening = aboveOrigin && open[cell - kBins];
				const bool underOpening = r + 1 < a_grid.rows && open[cell + kBins];
				if (atSide || overOpening || underOpening) {
					edge.nearest = edge.samples.empty() ? a_grid.t[cell] : (std::min)(edge.nearest, a_grid.t[cell]);
					edge.samples.push_back({ pos, a_grid.t[cell] });
				}
			}
			if (edge.samples.empty()) return edge;

			std::vector<std::uint8_t> seen(cellCount, 0);
			for (std::size_t start = 0; start < cellCount; ++start) {
				if (seen[start] || !open[start]) continue;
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

			edge.faceT.assign(cellCount, 0.0f);
			std::vector<float> rho(a_grid.rows);
			std::vector<float> z(a_grid.rows);
			for (std::size_t b = 0; b < kBins; ++b) {
				RE::NiPoint3 rayOrig{}, dir{};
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
						if (rho[low] <= 0.0f) continue;
						if (z[r] - z[low] > kFaceBridge) break;
						for (std::size_t high = r + 1; high < a_grid.rows && z[high] - z[low] <= kFaceBridge; ++high) {
							if (rho[high] <= 0.0f || z[high] <= z[low]) continue;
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
			RE::NiPoint3 newHeadPos{};
			float        pushDist{ 0.0f };
			bool         pushed{ false };
			bool         feathered{ false };
			bool         skullClamped{ false };
			bool         earOpening{ false };
			bool         circlet{ false };
		};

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
			const RE::NiPoint3 rayOrigin{ a_origin.x, a_origin.y, (std::min)(a_origin.z, a_vHead.z) };
			const RE::NiPoint3 vec = a_vHead - rayOrigin;
			const float        distV = RE::Length(vec);
			if (distV < kMinRayDist) return res;

			const RE::NiPoint3 dir = vec * (1.0f / distV);
			float              hitT = 0.0f;
			bool               hitHelmet = a_helmetBVH.IntersectClosest(rayOrigin, dir, kMinHitDist, distV + a_activeMargin, hitT);
			bool               hitOpening = false;
			float              margin = a_activeMargin;

			if (!hitHelmet && a_closedOpenings) {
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
					float      targetDist = std::clamp(hitT - margin, kMinRadius, distV);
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
						const float room = outerT > tHeadMax ? 0.5f * (outerT - tHeadMax) : 64.0f;
						const float over = PressBelow(distV, tHeadMax + 0.05f, tHeadMax + (std::min)(room, 0.05f + kBrokenEdgeHeadRoom));
						if (over > targetDist) {
							targetDist = (std::min)(over, distV);
							res.skullClamped = true;
						}
					} else if (hasHeadHit && distV >= tHeadMax && !hitOpening && !a_brokenEdge.samples.empty()) {
						const float away = a_brokenEdge.Distance(rayOrigin + dir * hitT) / kBrokenEdgeLap;
						if (away < 1.0f) {
							const float over = PressBelow(distV, tHeadMax + 0.05f, tHeadMax + 0.05f + kBrokenEdgeHeadRoom);
							targetDist += (1.0f - away * away) * ((std::max)(over, targetDist) - targetDist);
						}
					}

					if (!hitOpening) {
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

			if (a_rimProfile.valid && a_vHead.z < a_origin.z) {
				const std::size_t bin = AzimuthToBin(a_vHead.x - a_origin.x, a_vHead.y - a_origin.y);
				if (a_rimProfile.hasRim[bin] && a_vHead.z < a_rimProfile.rimZ[bin]) {
					const float dz = a_rimProfile.rimZ[bin] - a_vHead.z;
					const float rimT = a_rimProfile.rimT[bin];
					float       tHeadMax = 0.0f;
					const bool  hasHeadHit = !a_headBVH.Empty() &&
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
							a_rimFeatherHeight, 24.0f);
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

		// =========================================================================
		// Cover Classification, Spatial Hash Grid, SMP Lock & Outside-Shell Helpers
		// =========================================================================
		enum class VertexCover : std::uint8_t
		{
			kUnknown,
			kOpen,
			kCovered
		};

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
					const RE::NiPoint3 dir{ cosE * cosA, cosE * sinA, std::sin(elev) };
					float              tIn = 0.0f;
					float              tOut = 0.0f;
					if (a_circletBVH.IntersectClosest(a_origin, dir, kMinHitDist, 64.0f, tIn)) {
						const float       rawOut = a_circletBVH.IntersectFarthest(a_origin, dir, kMinHitDist, 64.0f, tOut) ? tOut : tIn;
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

				const float       lowE = minE + static_cast<float>(lowRow) * elevStep;
				const float       highE = minE + static_cast<float>(highRow) * elevStep;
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
					const RE::NiPoint3 dirLow{ cosLow * cosA, cosLow * sinA, std::sin(lowE) };
					float              tHead = 0.0f;
					if (a_headBVH.IntersectFarthest(a_origin, dirLow, kMinHitDist, 64.0f, tHead)) {
						profile.lowHeadT[b] = tHead;
						profile.hasLowHead[b] = true;
					}
					const float        cosHigh = std::cos(highE);
					const RE::NiPoint3 dirHigh{ cosHigh * cosA, cosHigh * sinA, std::sin(highE) };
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
			const float        dist = RE::Length(vec);
			if (dist < kMinRayDist) {
				return a_push;
			}

			CircletProfile::Sample sample;
			if (!a_profile.Evaluate(p, sample)) {
				return a_push;
			}

			const RE::NiPoint3& rayOrigin = a_profile.origin;
			const RE::NiPoint3  dir = vec * (1.0f / dist);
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
			res.pushDist = RE::Length(res.newHeadPos - a_vHead);
			res.pushed = true;
			res.circlet = true;
			res.skullClamped = res.skullClamped || skullClamped;
			return res;
		}

		struct CircletStraddleResult
		{
			std::vector<std::uint8_t> adjusted;
			std::uint32_t             adjustedCount{ 0 };
		};

		CircletStraddleResult ApplyCircletTriangleClearance(
			const CircletProfile&             a_profile,
			const HelmetBVH&                  a_headBVH,
			const HelmetBVH&                  a_helmetBVH,
			float                             a_margin,
			const std::vector<std::uint16_t>& a_indices,
			std::vector<RE::NiPoint3>&        a_fittedHead,
			const std::vector<std::uint8_t>&  a_valid)
		{
			CircletStraddleResult out;
			const std::size_t     vertCount = a_fittedHead.size();
			const std::size_t     triCount = a_indices.size() / 3;
			if (!a_profile.valid || vertCount == 0 || triCount == 0 || a_valid.size() < vertCount) {
				return out;
			}

			const float        influenceArc = (std::max)(a_profile.featherHeight, 3.0f);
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
				const float distS = RE::Length(a_s - a_profile.origin);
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
				const float         l01 = RE::Length(p1 - p0);
				const float         l12 = RE::Length(p2 - p1);
				const float         l20 = RE::Length(p0 - p2);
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
				const float        dist = RE::Length(vec);
				if (dist < kMinRayDist) {
					continue;
				}
				const RE::NiPoint3 dir = vec * (1.0f / dist);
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
						out.adjusted.assign(vertCount, 0u);
					}
					out.adjusted[v] = 1u;
					++out.adjustedCount;
				}
			}
			return out;
		}

		bool IsOutsideHelmetShell(
			const RE::NiPoint3&    a_p,
			const RE::NiPoint3&    a_origin,
			const HelmetBVH&       a_helmetBVH,
			const HelmetBVH&       a_headBVH,
			const BrokenShellEdge& a_brokenEdge) noexcept
		{
			const RE::NiPoint3 rayOrigin{ a_origin.x, a_origin.y, (std::min)(a_origin.z, a_p.z) };
			const RE::NiPoint3 vec = a_p - rayOrigin;
			const float        dist = RE::Length(vec);
			if (dist < kMinRayDist || dist - kOutsideShellTolerance <= kMinHitDist) return false;
			const RE::NiPoint3 dir = vec * (1.0f / dist);
			float              hitT = 0.0f;
			if (!a_helmetBVH.IntersectClosest(rayOrigin, dir, kMinHitDist, dist - kOutsideShellTolerance, hitT)) {
				return false;
			}
			float skinT = 0.0f;
			float outerT = 0.0f;
			if (a_helmetBVH.IntersectClosest(rayOrigin, dir, dist - kOutsideShellTolerance, 64.0f, outerT) &&
			    !a_headBVH.Empty() && a_headBVH.IntersectFarthest(rayOrigin, dir, kMinHitDist, 64.0f, skinT) &&
			    hitT <= skinT + kUnderSkin && IsLiningUnderSkin(a_helmetBVH, rayOrigin, dir, skinT, false, outerT)) {
				if (outerT >= dist - kOutsideShellTolerance) {
					return false;
				}
				hitT = outerT;
			}
			return a_brokenEdge.samples.empty() || a_brokenEdge.Distance(rayOrigin + dir * hitT) >= kBrokenEdgeLap;
		}

		VertexCover ClassifyHeadgearCover(
			const RE::NiPoint3&    a_vHead,
			const RE::NiPoint3&    a_origin,
			const HelmetBVH&       a_helmetBVH,
			const HelmetCoverGrid* a_closedOpenings = nullptr) noexcept
		{
			const RE::NiPoint3 rayOrigin{ a_origin.x, a_origin.y, (std::min)(a_origin.z, a_vHead.z) };
			const RE::NiPoint3 vec = a_vHead - rayOrigin;
			const float        distV = RE::Length(vec);
			if (distV < kMinRayDist) return VertexCover::kOpen;
			float hitT = 0.0f;
			if (a_helmetBVH.IntersectClosest(rayOrigin, vec * (1.0f / distV), kMinHitDist, 64.0f, hitT)) {
				return VertexCover::kCovered;
			}
			return a_closedOpenings &&
			               (a_closedOpenings->LookupClosedOpening(a_vHead, a_origin, hitT) ||
			                a_closedOpenings->IsSet(a_closedOpenings->enclosed, a_vHead, a_origin))
			           ? VertexCover::kCovered
			           : VertexCover::kOpen;
		}

		class VertexHashGrid
		{
		public:
			explicit VertexHashGrid(float a_cellSize) noexcept : _invCell(1.0f / a_cellSize) {}

			void Add(const RE::NiPoint3& a_p, std::uint32_t a_idx)
			{
				_cells[Key(Cell(a_p.x), Cell(a_p.y), Cell(a_p.z))].push_back(a_idx);
			}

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
							if (it == _cells.end()) continue;
							for (const auto j : it->second) {
								const float d2 = RE::SqrLength(a_pos[j] - a_p);
								if (d2 <= a_maxSq && (best < 0.0f || d2 < best)) best = d2;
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
					deep[i] = (a_cover[i] == VertexCover::kCovered);
				}
				return deep;
			}

			VertexHashGrid openGrid(a_depth);
			for (std::uint32_t i = 0; i < a_pos.size(); ++i) {
				if (a_cover[i] == VertexCover::kOpen) openGrid.Add(a_pos[i], i);
			}
			const float depthSq = a_depth * a_depth;
			for (std::uint32_t i = 0; i < a_pos.size(); ++i) {
				if (a_cover[i] == VertexCover::kCovered) {
					deep[i] = openGrid.NearestSq(a_pos[i], a_pos, depthSq) < 0.0f;
				}
			}
			return deep;
		}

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
			if (!anyCovered || a_blendDist < 0.01f) return keep;

			VertexHashGrid coveredGrid(a_blendDist);
			for (std::uint32_t i = 0; i < a_pos.size(); ++i) {
				if (a_cover[i] == VertexCover::kCovered) coveredGrid.Add(a_pos[i], i);
			}
			const float blendSq = a_blendDist * a_blendDist;
			for (std::uint32_t i = 0; i < a_pos.size(); ++i) {
				if (a_cover[i] != VertexCover::kOpen) continue;
				const float d2 = coveredGrid.NearestSq(a_pos[i], a_pos, blendSq);
				if (d2 >= 0.0f) {
					const float s = std::sqrt(d2) / a_blendDist;
					keep[i] = s * s * (3.0f - 2.0f * s);
				}
			}
			return keep;
		}

		// =========================================================================
		// Path 2: LE SMP Hair Weight Rim-Lock on NiSkinPartition::Partition
		// =========================================================================
		// Stage Fit Memos (v1.4.0)
		// =========================================================================
		struct SceneFitResult
		{
			CircletProfile      circletProfile;
			HelmetCoverGrid     coverGrid;
			AzimuthalRimProfile rimProfile;
			BrokenShellEdge     brokenEdge;
			OpeningEdge         openingEdge;
		};

		struct HairPushResult
		{
			std::vector<RE::NiPoint3> solvedRaw;
			std::vector<RE::NiPoint3> fittedHead;
			std::uint32_t             pushedVerts{ 0 };
			std::uint32_t             circletVerts{ 0 };
			std::uint32_t             maxPushIdx{ 0 };
			float                     maxPushDist{ 0.0f };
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

		constexpr std::size_t kMiB = 1024 * 1024;

		FitMemo<CutShell>                  g_cutShellMemo(16);
		FitMemo<SceneFitResult>            g_sceneFitMemo(16);
		FitMemo<HairPushResult>            g_hairPushMemo(96, 32 * kMiB);
		FitMemo<SmpLockResult>             g_smpLockMemo(96);
		FitMemo<CoverCullResult>           g_coverCullMemo(96);
		FitMemo<std::vector<std::uint8_t>> g_triOutsideMemo(192);

		void ClearFitMemos()
		{
			g_cutShellMemo.Clear();
			g_sceneFitMemo.Clear();
			g_hairPushMemo.Clear();
			g_smpLockMemo.Clear();
			g_coverCullMemo.Clear();
			g_triOutsideMemo.Clear();
			g_helmetBVHMemo.Clear();
			g_headBVHMemo.Clear();
		}

		// Guardrail #3: requires m_pucBonePalette != nullptr, checks m_usBones < 24
		// =========================================================================
		bool ApplyCoveredSmpHairLockLE(
			RE::FormID                              a_actorID,
			const std::vector<RE::NiTriBasedGeom*>& a_hairGeoms,
			const RE::NiPoint3&                     a_origin,
			const HelmetBVH&                        a_helmetBVH,
			const HelmetCoverGrid*                  a_closedOpenings,
			float                                   a_blendDist,
			std::uint64_t                           a_sceneKey,
			FitCacheStats&                          a_cacheStats,
			bool                                    a_debugLog)
		{
			if (a_helmetBVH.Empty()) return true;

			bool complete = true;
			for (auto* geom : a_hairGeoms) {
				if (!geom || IsCollisionProxyGeometry(geom) || !HasSmpPhysicsBones(geom)) continue;
				auto* gd = geom->m_spModelData;
				if (!gd || !gd->m_pkVertex || gd->m_usVertices == 0) continue;

				RE::NiTransform skinToHeadBone;
				std::uint32_t   headGlobalIdx = 0;
				if (!FindHeadBoneSkinToBone(geom, skinToHeadBone, &headGlobalIdx) || headGlobalIdx > 0xFFFFu) continue;

				std::vector<RE::NiPoint3> restPos;
				{
					std::scoped_lock lock(g_cacheMutex);
					if (auto aIt = g_actorStates.find(a_actorID); aIt != g_actorStates.end()) {
						if (auto vIt = aIt->second.vertexBackups.find(geom); vIt != aIt->second.vertexBackups.end()) {
							restPos = vIt->second.originalPositions;
						}
					}
				}
				if (restPos.empty()) {
					restPos.assign(gd->m_pkVertex, gd->m_pkVertex + gd->m_usVertices);
				}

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
							if (cover[v] == VertexCover::kCovered) ++computed.coveredVerts;
						}
					}
					if (computed.coveredVerts > 0) {
						computed.keep = ComputeSmpLockKeepFactors(headPos, cover, a_blendDist);
					}
					lockResult = g_smpLockMemo.Insert(lockKey, std::move(computed));
				}
				const std::uint32_t coveredVerts = lockResult->coveredVerts;
				if (coveredVerts == 0) continue;
				const std::vector<float>& keep = lockResult->keep;

				std::scoped_lock lock(g_cacheMutex);
				auto&            actorState = g_actorStates[a_actorID];
				auto*            skinPart = EnsureUniqueSkinPartitionLocked(a_actorID, actorState, geom);
				if (!skinPart || !skinPart->m_pkPartitions || skinPart->m_uiPartitions == 0) {
					complete = false;
					continue;
				}

				std::uint32_t totalLocked = 0;
				std::uint32_t totalEased = 0;
				bool          anyPartitionModified = false;

				const std::uint32_t numParts = (std::min)(skinPart->m_uiPartitions, 256u);
				for (std::uint32_t p = 0; p < numParts; ++p) {
					auto& part = skinPart->m_pkPartitions[p];
					// Guardrail #3: require non-null m_pucBonePalette, m_pfWeights, m_pusBones
					if (!part.m_pfWeights || !part.m_pucBonePalette || !part.m_pusBones ||
					    part.m_usVertices == 0 || part.m_usBonesPerVertex == 0 || part.m_usBonesPerVertex > 4) {
						continue;
					}

					// Locate head bone in partition-local bone palette m_pusBones
					std::int32_t localHeadIdx = -1;
					for (std::uint16_t b = 0; b < part.m_usBones; ++b) {
						if (part.m_pusBones[b] == static_cast<std::uint16_t>(headGlobalIdx)) {
							localHeadIdx = static_cast<std::int32_t>(b);
							break;
						}
					}

					std::uint16_t* origBonesPtr = nullptr;
					std::uint16_t* expandedBonesPtr = nullptr;
					std::uint16_t  origNumBones = part.m_usBones;

					if (localHeadIdx < 0) {
						if (part.m_usBones >= kMaxDX9PartitionBones) {
							if (a_debugLog) {
								logs::info("  [HairSolver:SmpLock] '{}' part[{}] skipped: m_usBones={} already at DX9 cap {}",
									SafeStr(RE::GetNiName(geom)), p, part.m_usBones, kMaxDX9PartitionBones);
							}
							continue;
						}
						// Verified IDA: m_usBones & m_pusBones are read dynamically each frame (not cached in m_pkBuffData)
						expandedBonesPtr = static_cast<std::uint16_t*>(
							RE::NiAllocate(static_cast<std::size_t>(part.m_usBones + 1u) * sizeof(std::uint16_t)));
						if (!expandedBonesPtr) continue;
						std::memcpy(expandedBonesPtr, part.m_pusBones, static_cast<std::size_t>(part.m_usBones) * sizeof(std::uint16_t));
						expandedBonesPtr[part.m_usBones] = static_cast<std::uint16_t>(headGlobalIdx);
						origBonesPtr = part.m_pusBones;
						localHeadIdx = static_cast<std::int32_t>(part.m_usBones);
					}

					const std::uint16_t bpv = part.m_usBonesPerVertex;
					const std::size_t   totalSlots = static_cast<std::size_t>(part.m_usVertices) * bpv;

					std::vector<float>        origWeights(part.m_pfWeights, part.m_pfWeights + totalSlots);
					std::vector<std::uint8_t> origPalette(part.m_pucBonePalette, part.m_pucBonePalette + totalSlots);

					std::uint32_t partLocked = 0;
					std::uint32_t partEased = 0;

					for (std::uint16_t lv = 0; lv < part.m_usVertices; ++lv) {
						const std::uint32_t gv = part.m_pusVertexMap ? part.m_pusVertexMap[lv] : lv;
						if (gv >= keep.size()) continue;
						const float kVal = keep[gv];
						if (!(kVal < 0.999f)) continue;
						const float clampedKeep = (std::max)(kVal, 0.0f);

						float*        wPtr = part.m_pfWeights + static_cast<std::size_t>(lv) * bpv;
						std::uint8_t* bPtr = part.m_pucBonePalette + static_cast<std::size_t>(lv) * bpv;

						float sum = 0.0f;
						bool  valid = true;
						for (std::uint16_t s = 0; s < bpv; ++s) {
							if (!std::isfinite(wPtr[s]) || wPtr[s] < 0.0f) {
								valid = false;
								break;
							}
							sum += wPtr[s];
						}
						if (!valid || sum < 1e-3f) continue;

						std::uint16_t slot = bpv;
						for (std::uint16_t s = 0; s < bpv && slot == bpv; ++s) {
							if (bPtr[s] == static_cast<std::uint8_t>(localHeadIdx) && wPtr[s] > 0.0f) slot = s;
						}
						for (std::uint16_t s = 0; s < bpv && slot == bpv; ++s) {
							if (wPtr[s] <= 0.0f) slot = s;
						}
						if (slot == bpv) {
							slot = 0;
							for (std::uint16_t s = 1; s < bpv; ++s) {
								if (wPtr[s] < wPtr[slot]) slot = s;
							}
						}

						for (std::uint16_t s = 0; s < bpv; ++s) {
							wPtr[s] *= clampedKeep;
						}
						wPtr[slot] += (1.0f - clampedKeep) * sum;
						bPtr[slot] = static_cast<std::uint8_t>(localHeadIdx);

						if (clampedKeep <= 0.0f) ++partLocked;
						else ++partEased;
					}

					if (partLocked + partEased == 0) {
						if (expandedBonesPtr) RE::NiFree(expandedBonesPtr);
						continue;
					}

					if (expandedBonesPtr) {
						part.m_pusBones = expandedBonesPtr;
						part.m_usBones = static_cast<std::uint16_t>(origNumBones + 1u);
					}

					PartitionWeightBackup backup;
					backup.skinPartRef.reset(skinPart);
					backup.geomDataRef.reset(gd);
					backup.partIndex = p;
					backup.origWeights = std::move(origWeights);
					backup.origPalette = std::move(origPalette);
					backup.origBonesPtr = origBonesPtr;
					backup.expandedBonesPtr = expandedBonesPtr;
					backup.origNumBones = origNumBones;
					actorState.weightBackups.push_back(std::move(backup));

					totalLocked += partLocked;
					totalEased += partEased;
					anyPartitionModified = true;
				}

				if (anyPartitionModified) {
					gd->MarkMutableDirty(kDirtyVertexMask);
					if (a_debugLog) {
						logs::info("  [HairSolver:SmpLock] '{}': locked={} eased={} (coveredVerts={}, blend={:.2f})",
							SafeStr(RE::GetNiName(geom)), totalLocked, totalEased, coveredVerts, a_blendDist);
					}
				}
			}
			return complete;
		}

		// =========================================================================
		// Path 3: LE Index Trimming (Hood Mode + Open-Helmet Outside-Shell + Deep SMP Cull)
		// Guardrail #1: Strip partitions (m_usStrips > 0) convert cleanly to triangle lists
		//               and restore exact original strip pointers/counts on undo.
		// =========================================================================
		enum class HairTrimMode : std::uint8_t
		{
			kHoodCut,
			kOpenHelmet
		};

		using FittedHairPositions = std::unordered_map<const RE::NiTriBasedGeom*, std::vector<RE::NiPoint3>>;
		using PinnedHairVertices = std::unordered_map<const RE::NiTriBasedGeom*, std::vector<std::uint32_t>>;

		struct HairTrimParams
		{
			HairTrimMode               mode{ HairTrimMode::kHoodCut };
			RE::NiPoint3               origin{};
			const HelmetBVH*           helmetBVH{ nullptr };
			const HelmetBVH*           headBVH{ nullptr };
			const BrokenShellEdge*     brokenEdge{ nullptr };
			bool                       keepHairInOpenings{ false };
			bool                       hideOutsideShell{ false };
			const FittedHairPositions* fittedHeadPos{ nullptr };
			const PinnedHairVertices*  pinnedVerts{ nullptr };
			bool                       cullDeepCoveredSmp{ false };
			float                      coveredCullDepth{ 0.0f };
			std::uint64_t              sceneKey{ 0 };
			FitCacheStats*             cacheStats{ nullptr };
		};

		enum class ShellSide : std::uint8_t
		{
			kOpen,
			kUnder,
			kThrough
		};

		bool IsInOpening(const RE::NiPoint3& a_p, const RE::NiPoint3& a_origin, const HelmetBVH& a_helmetBVH) noexcept
		{
			const RE::NiPoint3 rayOrigin{ a_origin.x, a_origin.y, (std::min)(a_origin.z, a_p.z) };
			const RE::NiPoint3 vec = a_p - rayOrigin;
			const float        dist = RE::Length(vec);
			float              hitT = 0.0f;
			return dist >= kMinRayDist && !a_helmetBVH.IntersectClosest(rayOrigin, vec * (1.0f / dist), kMinHitDist, dist + kOuterMetalReach, hitT);
		}

		template <class Fn>
		bool IsMostlyThrough(const RE::NiPoint3& a_p0, const RE::NiPoint3& a_p1, const RE::NiPoint3& a_p2, Fn&& a_sideOf)
		{
			const RE::NiPoint3 few[] = {
				a_p0, a_p1, a_p2,
				(a_p0 + a_p1) * 0.5f, (a_p1 + a_p2) * 0.5f, (a_p2 + a_p0) * 0.5f,
				(a_p0 + a_p1 + a_p2) * (1.0f / 3.0f)
			};
			const auto first = a_sideOf(few[0]);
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
					vertOutside[v] = (a_valid[v] && IsOutsideHelmetShell(a_fitted[v], a_origin, a_helmetBVH, a_headBVH, a_brokenEdge)) ? 1 : 0;
				}
			});
			return vertOutside;
		}

		std::vector<std::uint8_t> FindTrianglesOutsideShell(
			const std::vector<std::uint16_t>& a_globalIndices,
			const std::vector<RE::NiPoint3>&  a_fitted,
			const std::vector<bool>&          a_valid,
			const std::vector<std::uint8_t>&  a_vertOutside,
			const RE::NiPoint3&               a_origin,
			const HelmetBVH&                  a_helmetBVH,
			const HelmetBVH&                  a_headBVH,
			const BrokenShellEdge&            a_brokenEdge,
			bool                              a_keepInOpenings)
		{
			const std::size_t         triCount = a_globalIndices.size() / 3u;
			const std::size_t         vertCount = (std::min)({ a_fitted.size(), a_valid.size(), a_vertOutside.size() });
			std::vector<std::uint8_t> triOutside(triCount, 0);

			ParallelForRanges(triCount, 1024, [&](std::size_t a_begin, std::size_t a_end) {
				for (std::size_t t = a_begin; t < a_end; ++t) {
					const std::size_t i0 = a_globalIndices[t * 3 + 0];
					const std::size_t i1 = a_globalIndices[t * 3 + 1];
					const std::size_t i2 = a_globalIndices[t * 3 + 2];
					if (i0 >= vertCount || i1 >= vertCount || i2 >= vertCount ||
					    !a_valid[i0] || !a_valid[i1] || !a_valid[i2] || (i0 == i1 && i1 == i2)) {
						continue;
					}
					const RE::NiPoint3& p0 = a_fitted[i0];
					const RE::NiPoint3& p1 = a_fitted[i1];
					const RE::NiPoint3& p2 = a_fitted[i2];
					const auto          isOutside = [&](const RE::NiPoint3& a_p) {
						return IsOutsideHelmetShell(a_p, a_origin, a_helmetBVH, a_headBVH, a_brokenEdge);
					};
					if (!(a_vertOutside[i0] || a_vertOutside[i1] || a_vertOutside[i2] ||
					      isOutside((p0 + p1) * 0.5f) || isOutside((p1 + p2) * 0.5f) ||
					      isOutside((p2 + p0) * 0.5f) || isOutside((p0 + p1 + p2) * (1.0f / 3.0f)))) {
						continue;
					}
					triOutside[t] = (!a_keepInOpenings || IsMostlyThrough(p0, p1, p2, [&](const RE::NiPoint3& a_p) {
						return isOutside(a_p) ? ShellSide::kThrough : (IsInOpening(a_p, a_origin, a_helmetBVH) ? ShellSide::kOpen : ShellSide::kUnder);
					})) ? 1 : 0;
				}
			});
			return triOutside;
		}

		bool ApplyHairIndexBufferTrimLE(
			RE::FormID                              a_actorID,
			const std::vector<RE::NiTriBasedGeom*>& a_hairGeoms,
			const HairTrimParams&                   a_params,
			bool                                    a_debugLog)
		{
			const bool coveredMode = (a_params.mode == HairTrimMode::kOpenHelmet);
			if (coveredMode && (!a_params.helmetBVH || a_params.helmetBVH->Empty())) {
				return true;
			}
			bool complete = true;

			const RE::NiPoint3& origin = a_params.origin;
			const float         cutBottomZ = origin.z + Settings::GetHoodCutBottomOffsetZ();
			const float         cutBackY = origin.y + Settings::GetHoodCutBackOffsetY();
			const float         cutBackZ = origin.z + Settings::GetHoodCutBackOffsetZ();
			const float         cutFarBackY = origin.y + Settings::GetHoodCutFarBackOffsetY();

			for (auto* geom : a_hairGeoms) {
				if (!geom || IsCollisionProxyGeometry(geom) || !geom->m_spModelData || !geom->m_spModelData->m_pkVertex) {
					continue;
				}
				const bool deepCull = coveredMode && a_params.cullDeepCoveredSmp && HasSmpPhysicsBones(geom);
				const bool outsideCull = coveredMode && a_params.hideOutsideShell && a_params.fittedHeadPos;
				const std::vector<std::uint32_t>* pinned = nullptr;
				if (a_params.pinnedVerts) {
					if (auto pIt = a_params.pinnedVerts->find(geom); pIt != a_params.pinnedVerts->end() && !pIt->second.empty()) {
						pinned = &pIt->second;
					}
				}
				if (coveredMode && !deepCull && !outsideCull && !pinned) continue;

				RE::NiTransform skinToHeadBone;
				if (!FindHeadBoneSkinToBone(geom, skinToHeadBone)) continue;

				auto*               gd = geom->m_spModelData;
				const std::uint32_t vertCount = gd->m_usVertices;
				if (vertCount == 0) continue;

				std::vector<RE::NiPoint3> restPos;
				{
					std::scoped_lock lock(g_cacheMutex);
					if (auto aIt = g_actorStates.find(a_actorID); aIt != g_actorStates.end()) {
						if (auto vIt = aIt->second.vertexBackups.find(geom); vIt != aIt->second.vertexBackups.end()) {
							restPos = vIt->second.originalPositions;
						}
					}
				}
				if (restPos.empty()) {
					restPos.assign(gd->m_pkVertex, gd->m_pkVertex + vertCount);
				}

				std::vector<RE::NiPoint3> headPos(restPos.size());
				std::vector<bool>         validPos(restPos.size(), false);
				for (std::size_t v = 0; v < restPos.size(); ++v) {
					const auto& p = restPos[v];
					if (std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z)) {
						headPos[v] = skinToHeadBone * p;
						validPos[v] = true;
					}
				}

				const std::vector<RE::NiPoint3>* fitted = nullptr;
				if (outsideCull) {
					if (auto it = a_params.fittedHeadPos->find(geom);
					    it != a_params.fittedHeadPos->end() && it->second.size() == headPos.size()) {
						fitted = &it->second;
					}
				}
				if (coveredMode && !deepCull && !fitted && !pinned) continue;

				static const HelmetBVH       kEmptyHeadBVH;
				static const BrokenShellEdge kNoBrokenEdge;
				const HelmetBVH&             trimHeadBVH = a_params.headBVH ? *a_params.headBVH : kEmptyHeadBVH;
				const BrokenShellEdge&       trimBrokenEdge = a_params.brokenEdge ? *a_params.brokenEdge : kNoBrokenEdge;

				const bool                             useCache = coveredMode && a_params.sceneKey != 0;
				std::uint64_t                          cullKey = 0;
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
						computed.vertOutside = FindVerticesOutsideShell(*fitted, validPos, origin, *a_params.helmetBVH, trimHeadBVH, trimBrokenEdge);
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
				std::vector<bool>                hidden = cullResult->hidden;
				if (!coveredMode) {
					for (std::size_t v = 0; v < headPos.size(); ++v) {
						if (validPos[v]) {
							const RE::NiPoint3& V = headPos[v];
							hidden[v] = (V.z < cutBottomZ) || (V.y < cutBackY && V.z < cutBackZ) || (V.y < cutFarBackY);
						}
					}
				}

				auto getTriOutside = [&](const std::vector<std::uint16_t>& a_globalTris) -> std::shared_ptr<const std::vector<std::uint8_t>> {
					if (!fitted) {
						return nullptr;
					}
					std::shared_ptr<const std::vector<std::uint8_t>> triOutsidePtr;
					const std::uint64_t triKey = useCache ? FitHasher().Value(cullKey).Vector(a_globalTris).Finish() : 0;
					if (useCache) {
						triOutsidePtr = g_triOutsideMemo.Find(triKey);
						if (a_params.cacheStats) {
							a_params.cacheStats->Count(triOutsidePtr != nullptr);
						}
					}
					if (!triOutsidePtr) {
						auto computed = FindTrianglesOutsideShell(
							a_globalTris, *fitted, validPos, vertOutside, origin,
							*a_params.helmetBVH, trimHeadBVH, trimBrokenEdge, a_params.keepHairInOpenings);
						triOutsidePtr = useCache ? g_triOutsideMemo.Insert(triKey, std::move(computed)) :
						                           std::make_shared<const std::vector<std::uint8_t>>(std::move(computed));
					}
					return triOutsidePtr;
				};

				auto shouldCullTri = [&](std::uint16_t g0, std::uint16_t g1, std::uint16_t g2, bool a_outside) -> bool {
					if (pinned && std::any_of(pinned->begin(), pinned->end(), [&](std::uint32_t a_v) {
						    return g0 == a_v || g1 == a_v || g2 == a_v;
					    })) {
						return true;
					}
					if (a_outside) return true;
					if (g0 >= hidden.size() || g1 >= hidden.size() || g2 >= hidden.size()) return false;
					if (deepCull) {
						return hidden[g0] && hidden[g1] && hidden[g2];
					}
					if (!coveredMode) {
						return hidden[g0] || hidden[g1] || hidden[g2];
					}
					return false;
				};

				std::scoped_lock lock(g_cacheMutex);
				auto&            actorState = g_actorStates[a_actorID];
				auto*            skinPart = EnsureUniqueSkinPartitionLocked(a_actorID, actorState, geom);

				std::uint32_t geomCulledTris = 0;
				std::uint32_t geomTotalTris = 0;
				bool          anyModified = false;

				if (skinPart && skinPart->m_pkPartitions && skinPart->m_uiPartitions > 0) {
					const std::uint32_t numParts = (std::min)(skinPart->m_uiPartitions, 256u);
					for (std::uint32_t p = 0; p < numParts; ++p) {
						auto& part = skinPart->m_pkPartitions[p];
						if (!part.m_pusTriList) continue;

						if (part.m_usStrips > 0 && part.m_pusStripLengths) {
							// Guardrail #1: Strip partition -> unroll to local-index triangle list, filter, swap to list!
							std::vector<std::uint16_t> localTris;
							std::vector<std::uint16_t> globalTris;
							std::size_t                offset = 0;
							for (std::uint16_t s = 0; s < part.m_usStrips; ++s) {
								const std::uint16_t len = part.m_pusStripLengths[s];
								for (std::uint16_t i = 0; i + 2 < len; ++i) {
									const std::uint16_t r0 = part.m_pusTriList[offset + i];
									const std::uint16_t r1 = (i & 1u) ? part.m_pusTriList[offset + i + 2] : part.m_pusTriList[offset + i + 1];
									const std::uint16_t r2 = (i & 1u) ? part.m_pusTriList[offset + i + 1] : part.m_pusTriList[offset + i + 2];
									if (r0 == r1 || r1 == r2 || r0 == r2) continue;

									const bool mapLocal = (part.m_pusVertexMap != nullptr && part.m_usVertices > 0 &&
									                       r0 < part.m_usVertices && r1 < part.m_usVertices && r2 < part.m_usVertices);
									const std::uint16_t g0 = mapLocal ? part.m_pusVertexMap[r0] : r0;
									const std::uint16_t g1 = mapLocal ? part.m_pusVertexMap[r1] : r1;
									const std::uint16_t g2 = mapLocal ? part.m_pusVertexMap[r2] : r2;
									if (g0 >= vertCount || g1 >= vertCount || g2 >= vertCount) continue;

									localTris.push_back(r0);
									localTris.push_back(r1);
									localTris.push_back(r2);
									globalTris.push_back(g0);
									globalTris.push_back(g1);
									globalTris.push_back(g2);
								}
								offset += len;
							}

							const std::size_t triCount = globalTris.size() / 3u;
							if (triCount == 0) continue;
							geomTotalTris += static_cast<std::uint32_t>(triCount);

							static const std::vector<std::uint8_t> kNoTriOutside;
							const auto                             triOutsidePtr = getTriOutside(globalTris);
							const std::vector<std::uint8_t>&       triOutside = triOutsidePtr ? *triOutsidePtr : kNoTriOutside;

							std::vector<std::uint16_t> keptLocal;
							keptLocal.reserve(localTris.size());
							std::uint32_t partCulled = 0;
							for (std::size_t t = 0; t < triCount; ++t) {
								const bool outside = !triOutside.empty() && triOutside[t] != 0;
								if (shouldCullTri(globalTris[t * 3], globalTris[t * 3 + 1], globalTris[t * 3 + 2], outside)) {
									++partCulled;
								} else {
									keptLocal.push_back(localTris[t * 3 + 0]);
									keptLocal.push_back(localTris[t * 3 + 1]);
									keptLocal.push_back(localTris[t * 3 + 2]);
								}
							}

							if (partCulled == 0) continue;
							// Keep at least 1 degenerate tri so DX9 never gets a 0-byte IB
							if (keptLocal.empty()) {
								keptLocal = { 0, 0, 0 };
							}
							const std::uint16_t keptTris = static_cast<std::uint16_t>(keptLocal.size() / 3u);
							auto* newList = static_cast<std::uint16_t*>(RE::NiAllocate(keptLocal.size() * sizeof(std::uint16_t)));
							if (!newList) continue;
							std::memcpy(newList, keptLocal.data(), keptLocal.size() * sizeof(std::uint16_t));

							PartitionIndexBackup backup;
							backup.skinPartRef.reset(skinPart);
							backup.geomDataRef.reset(gd);
							backup.partIndex = p;
							backup.wasStrip = true;
							backup.origStripTriListPtr = part.m_pusTriList;
							backup.origStripLengthsPtr = part.m_pusStripLengths;
							backup.origNumStrips = part.m_usStrips;
							backup.origNumTriangles = part.m_usTriangles;
							backup.allocatedListPtr = newList;
							actorState.indexBackups.push_back(std::move(backup));

							// Verified IDA (0x00CD3F10 + 0x00CD7870): DX9 reads m_usStrips dynamically each draw
							part.m_usStrips = 0;
							part.m_pusStripLengths = nullptr;
							part.m_pusTriList = newList;
							part.m_usTriangles = keptTris;

							geomCulledTris += partCulled;
							anyModified = true;
						} else if (part.m_usTriangles > 0) {
							// Standard triangle list partition
							const std::uint32_t triCount = part.m_usTriangles;
							const std::uint32_t idxCount = triCount * 3u;
							geomTotalTris += triCount;

							bool isLocal = (part.m_pusVertexMap != nullptr && part.m_usVertices > 0);
							if (isLocal) {
								for (std::uint32_t k = 0; k < idxCount; ++k) {
									if (part.m_pusTriList[k] >= part.m_usVertices) {
										isLocal = false;
										break;
									}
								}
							}
							std::vector<std::uint16_t> globalTris(idxCount);
							for (std::uint32_t k = 0; k < idxCount; ++k) {
								globalTris[k] = isLocal ? part.m_pusVertexMap[part.m_pusTriList[k]] : part.m_pusTriList[k];
							}

							static const std::vector<std::uint8_t> kNoTriOutside;
							const auto                             triOutsidePtr = getTriOutside(globalTris);
							const std::vector<std::uint8_t>&       triOutside = triOutsidePtr ? *triOutsidePtr : kNoTriOutside;

							std::vector<std::uint16_t> origIndices(part.m_pusTriList, part.m_pusTriList + idxCount);
							std::uint32_t              partCulled = 0;
							for (std::uint32_t t = 0; t < triCount; ++t) {
								const bool outside = !triOutside.empty() && triOutside[t] != 0;
								if (shouldCullTri(globalTris[t * 3], globalTris[t * 3 + 1], globalTris[t * 3 + 2], outside)) {
									part.m_pusTriList[t * 3 + 0] = 0;
									part.m_pusTriList[t * 3 + 1] = 0;
									part.m_pusTriList[t * 3 + 2] = 0;
									++partCulled;
								}
							}

							if (partCulled == 0) continue;

							PartitionIndexBackup backup;
							backup.skinPartRef.reset(skinPart);
							backup.geomDataRef.reset(gd);
							backup.partIndex = p;
							backup.wasStrip = false;
							backup.origTriList = std::move(origIndices);
							actorState.indexBackups.push_back(std::move(backup));

							geomCulledTris += partCulled;
							anyModified = true;
						}
					}
				} else if (RE::IsNiKindOf(gd->GetRTTI(), reinterpret_cast<const RE::NiRTTI*>(RE::NiRTTIAddr::NiTriShapeData))) {
					// Unskinned NiTriShapeData fallback
					auto* ts = static_cast<RE::NiTriShapeData*>(gd);
					if (ts->m_pusTriList && ts->m_uiTriListLength >= 3) {
						const std::uint32_t        triCount = ts->m_uiTriListLength / 3u;
						geomTotalTris += triCount;
						std::vector<std::uint16_t> origIndices(ts->m_pusTriList, ts->m_pusTriList + ts->m_uiTriListLength);
						static const std::vector<std::uint8_t> kNoTriOutside;
						const auto                             triOutsidePtr = getTriOutside(origIndices);
						const std::vector<std::uint8_t>&       triOutside = triOutsidePtr ? *triOutsidePtr : kNoTriOutside;

						std::uint32_t partCulled = 0;
						for (std::uint32_t t = 0; t < triCount; ++t) {
							const bool outside = !triOutside.empty() && triOutside[t] != 0;
							if (shouldCullTri(origIndices[t * 3], origIndices[t * 3 + 1], origIndices[t * 3 + 2], outside)) {
								ts->m_pusTriList[t * 3 + 0] = 0;
								ts->m_pusTriList[t * 3 + 1] = 0;
								ts->m_pusTriList[t * 3 + 2] = 0;
								++partCulled;
							}
						}
						if (partCulled > 0) {
							PartitionIndexBackup backup;
							backup.geomDataRef.reset(gd);
							backup.wasStrip = false;
							backup.origTriList = std::move(origIndices);
							actorState.indexBackups.push_back(std::move(backup));
							geomCulledTris += partCulled;
							anyModified = true;
						}
					}
				}

				if (anyModified) {
					gd->MarkMutableDirty(kDirtyIndexMask);
					if (a_debugLog) {
						logs::info("  [HairSolver:Trim] '{}': culled {}/{} tris (mode={})",
							SafeStr(RE::GetNiName(geom)), geomCulledTris, geomTotalTris, coveredMode ? "OpenHelmet" : "HoodCut");
					}
				}
			}
			return complete;
		}

		HairBase::BufferContents InspectVertexBufferLocked(HairVertexBackup& a_backup, RE::NiTriBasedGeom* a_geom)
		{
			const std::size_t count = a_backup.vertexCount;
			auto*             gd = a_backup.activeDataRef.get();
			if (!a_geom || !gd || gd != a_geom->m_spModelData || !gd->m_pkVertex || gd->m_usVertices != count ||
			    count == 0 || a_backup.deformedPositions.size() != count || a_backup.originalPositions.size() != count) {
				return HairBase::BufferContents::kOurFit;
			}

			std::vector<RE::NiPoint3> current(gd->m_pkVertex, gd->m_pkVertex + count);
			const bool                tookFitBefore = a_backup.takenFit.Active();
			const auto                contents = HairBase::InspectBuffer(
				current,
				a_backup.deformedPositions,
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

		HairVertexBackup* EnsureVertexBackupLocked(
			RE::FormID          a_actorID,
			ActorSolverState&   a_state,
			RE::NiTriBasedGeom* a_geom)
		{
			if (!a_geom || !a_geom->m_spModelData || !a_geom->m_spModelData->m_pkVertex || a_geom->m_spModelData->m_usVertices == 0) {
				return nullptr;
			}
			auto*               gd = a_geom->m_spModelData;
			const std::uint16_t vc = gd->m_usVertices;
			const std::string   name = SafeStr(RE::GetNiName(a_geom));

			if (auto it = a_state.vertexBackups.find(a_geom); it != a_state.vertexBackups.end()) {
				if (it->second.activeDataRef.get() == gd && it->second.vertexCount == vc) {
					it->second.geomRef.reset(a_geom);
					if (!Interop::IsShapeClaimed(a_actorID, a_geom)) {
						InspectVertexBufferLocked(it->second, a_geom);
					}
					return std::addressof(it->second);
				}
			}

			// Protocol v2: ask DHP_LE for pristine vanilla rest positions before snapshotting.
			// If DHP_LE answers, it already owns this CoW NiGeometryData — adopt it in place
			// so neither plugin orphans the other's pointer on unequip.
			std::vector<RE::NiPoint3> interopPristine;
			const bool hasInteropPristine =
				Interop::QueryOriginalRestPose(a_actorID, a_geom, gd, vc, interopPristine) &&
				interopPristine.size() == vc;

			// Copy-on-Write check: clone NiGeometryData if shared (m_refCount > 1 or owned by another actor)
			RE::NiGeometryData* origShared = nullptr;
			auto ownerIt = g_ownedGeomDataToActor.find(gd);
			const bool ownedByOther = (ownerIt != g_ownedGeomDataToActor.end() && ownerIt->second != a_actorID);
			const bool alreadyOurs = (ownerIt != g_ownedGeomDataToActor.end() && ownerIt->second == a_actorID);
			if (!hasInteropPristine && !alreadyOurs && (gd->m_refCount > 1 || ownedByOther)) {
				if (auto* cloned = CloneGeometryDataForCoW(gd)) {
					origShared = gd;
					a_geom->SetModelData(cloned);
					gd = cloned;
				}
			}
			g_ownedGeomDataToActor[gd] = a_actorID;

			HairVertexBackup backup;
			backup.shapeName = name;
			backup.geomRef.reset(a_geom);
			backup.activeDataRef.reset(gd);
			if (origShared) {
				backup.origSharedDataRef.reset(origShared);
			}
			backup.vertexCount = vc;
			if (hasInteropPristine) {
				backup.originalPositions = std::move(interopPristine);
			} else {
				backup.originalPositions.assign(gd->m_pkVertex, gd->m_pkVertex + vc);
			}
			if (auto* baseMorph = RE::FindFaceGenBaseMorphExtraData(a_geom);
			    baseMorph && baseMorph->vertexData && baseMorph->vertexCount == vc) {
				backup.baseMorphRef.reset(baseMorph);
				backup.hadMorphBase = true;
				backup.originalBaseMorphPositions.assign(baseMorph->vertexData, baseMorph->vertexData + vc);
			}

			auto [insIt, _] = a_state.vertexBackups.insert_or_assign(a_geom, std::move(backup));
			return std::addressof(insIt->second);
		}
		void RestoreCoWGeometryDataLocked(ActorSolverState& a_state)
		{
			for (auto& [_, backup] : a_state.vertexBackups) {
				if (auto* baseMorph = backup.baseMorphRef.get();
				    baseMorph && baseMorph->vertexData &&
				    !backup.originalBaseMorphPositions.empty() &&
				    baseMorph->vertexCount == backup.originalBaseMorphPositions.size()) {
					std::memcpy(baseMorph->vertexData, backup.originalBaseMorphPositions.data(),
						backup.originalBaseMorphPositions.size() * sizeof(RE::NiPoint3));
				}
				auto* geom = backup.geomRef.get();
				auto* gd = backup.activeDataRef.get();
				if (backup.origSharedDataRef && geom && geom->m_spModelData == gd) {
					geom->SetModelData(backup.origSharedDataRef.get());
				}
			}
		}

		// =========================================================================
		// Verified LE Vtable & CALL Hooks (TESV.exe 1.9.32.0.8)
		// =========================================================================
		using FaceGenOnVisibleFn        = int(__thiscall*)(RE::BSFaceGenNiNode*, void*, std::int32_t);
		using FaceGenUpdateHeadFn       = void(__thiscall*)(RE::BSFaceGenNiNode*, std::uint8_t);
		using PlayerUpdateFn            = void(__thiscall*)(RE::PlayerCharacter*, float);
		using PlayerOnItemEquippedFn    = char(__thiscall*)(RE::PlayerCharacter*, bool);
		using CharacterSet3DFn          = char(__thiscall*)(RE::Character*, RE::NiAVObject*, bool);
		using CharacterOnItemEquippedFn = char(__thiscall*)(RE::Character*, bool);

		FaceGenOnVisibleFn        g_origFaceGenOnVisible{ nullptr };
		FaceGenUpdateHeadFn       g_origFaceGenUpdateHead{ nullptr };
		PlayerUpdateFn            g_origPlayerUpdate{ nullptr };
		PlayerOnItemEquippedFn    g_origPlayerOnItemEquipped{ nullptr };
		CharacterSet3DFn          g_origCharacterSet3D{ nullptr };
		CharacterOnItemEquippedFn g_origCharacterOnItemEquipped{ nullptr };

		std::uintptr_t PatchVTableSlotRW(std::uintptr_t a_vtableAddr, std::size_t a_slotIdx, std::uintptr_t a_newFn) noexcept
		{
			auto* slot = reinterpret_cast<std::uintptr_t*>(a_vtableAddr + a_slotIdx * sizeof(std::uintptr_t));
			DWORD oldProtect = 0;
			if (!::VirtualProtect(slot, sizeof(std::uintptr_t), PAGE_READWRITE, &oldProtect)) {
				return 0;
			}
			const std::uintptr_t orig = *slot;
			*slot = a_newFn;
			::VirtualProtect(slot, sizeof(std::uintptr_t), oldProtect, &oldProtect);
			return orig;
		}

		bool PatchRel32Call(std::uintptr_t a_callSiteAddr, std::uintptr_t a_expectedTarget, std::uintptr_t a_newTarget) noexcept
		{
			auto* bytes = reinterpret_cast<std::uint8_t*>(a_callSiteAddr);
			if (bytes[0] != 0xE8) {
				return false;
			}
			std::int32_t origRel = 0;
			std::memcpy(&origRel, bytes + 1, sizeof(origRel));
			const std::uintptr_t origTarget = static_cast<std::uintptr_t>(
				static_cast<std::intptr_t>(a_callSiteAddr + 5) + origRel);
			if (origTarget != a_expectedTarget) {
				return false;
			}

			DWORD oldProtect = 0;
			if (!::VirtualProtect(bytes, 5, PAGE_EXECUTE_READWRITE, &oldProtect)) {
				return false;
			}
			const auto newRel = static_cast<std::int32_t>(
				static_cast<std::intptr_t>(a_newTarget) - static_cast<std::intptr_t>(a_callSiteAddr + 5));
			std::memcpy(bytes + 1, &newRel, sizeof(newRel));
			::VirtualProtect(bytes, 5, oldProtect, &oldProtect);
			::FlushInstructionCache(::GetCurrentProcess(), bytes, 5);
			return true;
		}

		void __fastcall Hook_FaceGenUpdateHead(
			RE::BSFaceGenNiNode* a_this,
			void*,
			std::uint8_t         a_flag)
		{
			if (g_origFaceGenUpdateHead) {
				g_origFaceGenUpdateHead(a_this, a_flag);
			}

			// Re-apply deformed hair vertices immediately AFTER BSFaceGenNiNode::UpdateHead (0x005A8570)
			// and BEFORE DX9 PackSkinnedMesh renders the frame.
			if (a_this) {
				const auto activeCount = g_activeDeformationCount.load(std::memory_order_acquire);
				if (activeCount > 0) {
					if (activeCount != 1 || a_this == g_singleActiveFaceNode.load(std::memory_order_acquire)) {
						ReapplyIfOverwritten("BSFaceGenNiNode::UpdateHead", a_this, false);
					}
				}
			}
		}

		int __fastcall Hook_FaceGenOnVisible(
			RE::BSFaceGenNiNode* a_this,
			void*,
			void*                a_cullingProcess,
			std::int32_t         a_alphaGroupIndex)
		{
			// Match upstream SE HairSolver.cpp:2911-2925:
			// Re-apply deformed vertices BEFORE NiNode::OnVisible submits geometry to DX9,
			// and do NOT gate on IsOnMainThread() because LE runs OnVisible on culling worker threads.
			if (a_this) {
				thread_local bool s_inFaceGenOnVisible = false;
				if (!s_inFaceGenOnVisible) {
					s_inFaceGenOnVisible = true;
					const auto activeCount = g_activeDeformationCount.load(std::memory_order_acquire);
					if (activeCount > 0) {
						if (activeCount != 1 || a_this == g_singleActiveFaceNode.load(std::memory_order_acquire)) {
							ReapplyIfOverwritten("BSFaceGenNiNode::OnVisible", a_this, false);
						}
					}
					if (HeadgearInspector::IsSmpProbeActive()) {
						HeadgearInspector::OnFaceGenOnVisibleForProbe(a_this);
					}
					s_inFaceGenOnVisible = false;
				}
			}

			return g_origFaceGenOnVisible
				? g_origFaceGenOnVisible(a_this, a_cullingProcess, a_alphaGroupIndex)
				: 0;
		}

		void __fastcall Hook_PlayerUpdate(RE::PlayerCharacter* a_this, void*, float a_delta)
		{
			if (g_origPlayerUpdate) {
				g_origPlayerUpdate(a_this, a_delta);
			}
			NoteMainThread();
			if (a_this) {
				HeadgearInspector::OnPlayerUpdateTick(a_this);
			}
		}

		char __fastcall Hook_PlayerOnItemEquipped(RE::PlayerCharacter* a_this, void*, bool a_playAnim)
		{
			const char result = g_origPlayerOnItemEquipped ? g_origPlayerOnItemEquipped(a_this, a_playAnim) : 0;
			if (a_this && Settings::IsEnabled()) {
				HeadgearInspector::OnPlayerItemEquippedSync(a_this);
			}
			return result;
		}

		char __fastcall Hook_CharacterSet3D(
			RE::Character*  a_this,
			void*,
			RE::NiAVObject* a_object,
			bool            a_queue3DTasks)
		{
			if (a_this && a_object == nullptr && !a_this->IsPlayerRef()) {
				HeadgearInspector::OnActor3DDetaching(a_this->GetFormID());
			}
			const char result = g_origCharacterSet3D ? g_origCharacterSet3D(a_this, a_object, a_queue3DTasks) : 0;
			if (a_this && a_object != nullptr && !a_this->IsPlayerRef() &&
			    Settings::IsEnabled() && Settings::IsEnableNPCs()) {
				HeadgearInspector::OnNPC3DAttached(a_this);
			}
			return result;
		}

		char __fastcall Hook_CharacterOnItemEquipped(RE::Character* a_this, void*, bool a_playAnim)
		{
			const char result = g_origCharacterOnItemEquipped ? g_origCharacterOnItemEquipped(a_this, a_playAnim) : 0;
			if (a_this && !a_this->IsPlayerRef() && Settings::IsEnabled() && Settings::IsEnableNPCs()) {
				HeadgearInspector::OnNPCItemEquipped(a_this);
			}
			return result;
		}
	}

	// =========================================================================
	// Public API
	// =========================================================================
	void InstallHooks()
	{
		static std::atomic<bool> installed{ false };
		if (installed.exchange(true, std::memory_order_acq_rel)) {
			return;
		}

		constexpr std::uintptr_t kFaceGenVtbl   = RE::BSFaceGenNiNode::VTABLE_PRIMARY; // 0x010BEA8C
		constexpr std::uintptr_t kPlayerVtbl    = RE::PlayerCharacter::VTABLE_PRIMARY; // 0x010D201C
		constexpr std::uintptr_t kCharacterVtbl = RE::Character::VTABLE_PRIMARY;       // 0x010D16D4

		constexpr std::size_t kFaceGenOnVisibleSlot = RE::BSFaceGenNiNode::VSLOT_ONVISIBLE; // 0x29 (0x005A8D90)
		constexpr std::size_t kPlayerUpdateSlot     = 0xAC;                                 // 0x0074EF80
		constexpr std::size_t kOnItemEquippedSlot   = 0xB1;                                 // Player 0x00737AC0, Char 0x006CD7C0
		constexpr std::size_t kCharacterSet3DSlot   = 0x6C;                                 // 0x006C20D0

		g_origFaceGenOnVisible = reinterpret_cast<FaceGenOnVisibleFn>(
			PatchVTableSlotRW(kFaceGenVtbl, kFaceGenOnVisibleSlot, reinterpret_cast<std::uintptr_t>(&Hook_FaceGenOnVisible)));
		g_origPlayerUpdate = reinterpret_cast<PlayerUpdateFn>(
			PatchVTableSlotRW(kPlayerVtbl, kPlayerUpdateSlot, reinterpret_cast<std::uintptr_t>(&Hook_PlayerUpdate)));
		g_origPlayerOnItemEquipped = reinterpret_cast<PlayerOnItemEquippedFn>(
			PatchVTableSlotRW(kPlayerVtbl, kOnItemEquippedSlot, reinterpret_cast<std::uintptr_t>(&Hook_PlayerOnItemEquipped)));
		g_origCharacterSet3D = reinterpret_cast<CharacterSet3DFn>(
			PatchVTableSlotRW(kCharacterVtbl, kCharacterSet3DSlot, reinterpret_cast<std::uintptr_t>(&Hook_CharacterSet3D)));
		g_origCharacterOnItemEquipped = reinterpret_cast<CharacterOnItemEquippedFn>(
			PatchVTableSlotRW(kCharacterVtbl, kOnItemEquippedSlot, reinterpret_cast<std::uintptr_t>(&Hook_CharacterOnItemEquipped)));

		constexpr std::uintptr_t kFaceGenUpdateHeadTarget = 0x005A8570;
		constexpr std::uintptr_t kFaceGenUpdateHeadCall1  = 0x005A89A2; // in 0x005A8960 (FaceGen morph queue drain)
		constexpr std::uintptr_t kFaceGenUpdateHeadCall2  = 0x0069D190; // in 0x0069CBD0
		g_origFaceGenUpdateHead = reinterpret_cast<FaceGenUpdateHeadFn>(kFaceGenUpdateHeadTarget);
		const bool patchedCall1 = PatchRel32Call(kFaceGenUpdateHeadCall1, kFaceGenUpdateHeadTarget, reinterpret_cast<std::uintptr_t>(&Hook_FaceGenUpdateHead));
		const bool patchedCall2 = PatchRel32Call(kFaceGenUpdateHeadCall2, kFaceGenUpdateHeadTarget, reinterpret_cast<std::uintptr_t>(&Hook_FaceGenUpdateHead));

		logs::info(
			"[HairSolver] Installed LE hooks: BSFaceGenNiNode::OnVisible(0x{:X} -> 0x{:08X}), BSFaceGenNiNode::UpdateHead(0x005A89A2={}, 0x0069D190={}), PlayerCharacter::Update(0x{:X} -> 0x{:08X}), PlayerCharacter::OnItemEquipped(0x{:X} -> 0x{:08X}), Character::Set3D(0x{:X} -> 0x{:08X}), Character::OnItemEquipped(0x{:X} -> 0x{:08X})",
			kFaceGenOnVisibleSlot, reinterpret_cast<std::uintptr_t>(g_origFaceGenOnVisible),
			patchedCall1, patchedCall2,
			kPlayerUpdateSlot, reinterpret_cast<std::uintptr_t>(g_origPlayerUpdate),
			kOnItemEquippedSlot, reinterpret_cast<std::uintptr_t>(g_origPlayerOnItemEquipped),
			kCharacterSet3DSlot, reinterpret_cast<std::uintptr_t>(g_origCharacterSet3D),
			kOnItemEquippedSlot, reinterpret_cast<std::uintptr_t>(g_origCharacterOnItemEquipped));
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
		if (IsOnMainThread()) return;
		const auto count = g_offMainThreadWarnings.fetch_add(1, std::memory_order_relaxed);
		if (count < kMaxOffMainThreadWarnings) {
			logs::warn("[HairSolver] '{}' called off main thread for actor 0x{:08X}", a_where, a_actorID);
		}
	}

	bool HasActiveDeformation() noexcept
	{
		return g_activeDeformationCount.load(std::memory_order_acquire) > 0;
	}

	bool IsCollisionProxyGeometry(RE::NiTriBasedGeom* a_geom)
	{
		if (!a_geom) return true;
		if (!a_geom->m_spEffectState && !a_geom->m_spPropertyState) return true;
		const std::string_view name = RE::GetNiName(a_geom);
		return ContainsCaseInsensitive(name, "collision") ||
		       ContainsCaseInsensitive(name, "virtual") ||
		       ContainsCaseInsensitive(name, "proxy") ||
		       ContainsCaseInsensitive(name, "hdt_");
	}

	bool HasHeadBone(RE::NiTriBasedGeom* a_geom)
	{
		RE::NiTransform dummy;
		return FindHeadBoneSkinToBone(a_geom, dummy);
	}

	bool HasSmpPhysicsBones(RE::NiTriBasedGeom* a_geom)
	{
		if (!a_geom || !a_geom->m_spSkinInstance) return false;
		const auto* skinInst = a_geom->m_spSkinInstance;
		const auto* skinData = skinInst->m_spSkinData;
		if (!skinData || !skinInst->m_ppkBones || skinData->m_uiBones == 0 || skinData->m_uiBones >= 1024) return false;
		for (std::uint32_t i = 0; i < skinData->m_uiBones; ++i) {
			const auto* bone = skinInst->m_ppkBones[i];
			if (bone && IsPhysicsBoneName(RE::GetNiName(bone))) return true;
		}
		return false;
	}

	void LogHairLayout(RE::NiTriBasedGeom* a_geom)
	{
		if (!a_geom) return;
		const auto* data = a_geom->m_spModelData;
		const auto* skin = a_geom->m_spSkinInstance;
		const auto* part = skin ? skin->m_spSkinPartition : nullptr;
		logs::info(
			"  [HairLayout] '{}' verts={} dirty=0x{:04X} partitions={} smp={}",
			SafeStr(RE::GetNiName(a_geom)),
			data ? data->m_usVertices : 0u,
			data ? data->m_usDirtyFlags : 0u,
			part ? part->m_uiPartitions : 0u,
			HasSmpPhysicsBones(a_geom));
	}

	void ClearBackupCache()
	{
		{
			std::scoped_lock lock(g_cacheMutex);
			for (auto& [actorID, state] : g_actorStates) {
				RestoreActorWeightsLocked(actorID, state);
				RestoreActorIndicesLocked(actorID, state);
				RestoreCoWSkinPartitionsLocked(actorID, state);
				RestoreCoWGeometryDataLocked(state);
			}
			g_actorStates.clear();
			g_activeFaceNodeToActor.clear();
			g_ownedGeomDataToActor.clear();
			g_ownedSkinPartToActor.clear();
			Interop::ClearAll();
			g_singleActiveFaceNode.store(nullptr, std::memory_order_release);
			g_activeDeformationCount.store(0, std::memory_order_release);
		}
		ClearFitMemos();
	}

	void CleanupActor(RE::FormID a_actorID)
	{
		if (a_actorID == 0) return;
		std::scoped_lock lock(g_cacheMutex);
		if (auto it = g_actorStates.find(a_actorID); it != g_actorStates.end()) {
			RestoreActorWeightsLocked(a_actorID, it->second);
			RestoreActorIndicesLocked(a_actorID, it->second);
			RestoreCoWSkinPartitionsLocked(a_actorID, it->second);
			RestoreCoWGeometryDataLocked(it->second);
			for (auto gIt = g_ownedGeomDataToActor.begin(); gIt != g_ownedGeomDataToActor.end();) {
				if (gIt->second == a_actorID) gIt = g_ownedGeomDataToActor.erase(gIt);
				else ++gIt;
			}
			g_actorStates.erase(it);
			RefreshActiveFaceNodeIndexLocked();
		}
	}

	void CleanupAllNPCs(RE::FormID a_playerFormID)
	{
		std::scoped_lock lock(g_cacheMutex);
		bool             removedAny = false;
		for (auto it = g_actorStates.begin(); it != g_actorStates.end();) {
			if (it->first != a_playerFormID) {
				const RE::FormID id = it->first;
				RestoreActorWeightsLocked(id, it->second);
				RestoreActorIndicesLocked(id, it->second);
				RestoreCoWSkinPartitionsLocked(id, it->second);
				RestoreCoWGeometryDataLocked(it->second);
				for (auto gIt = g_ownedGeomDataToActor.begin(); gIt != g_ownedGeomDataToActor.end();) {
					if (gIt->second == id) gIt = g_ownedGeomDataToActor.erase(gIt);
					else ++gIt;
				}
				it = g_actorStates.erase(it);
				removedAny = true;
			} else {
				++it;
			}
		}
		if (removedAny) {
			RefreshActiveFaceNodeIndexLocked();
		}
	}

	void RestoreActorHair(RE::FormID a_actorID)
	{
		bool hadState = false;
		{
			std::scoped_lock lock(g_cacheMutex);
			auto             actorIt = g_actorStates.find(a_actorID);
			if (actorIt == g_actorStates.end()) {
				Interop::BroadcastActorCleared(a_actorID, 0);
				return;
			}
			hadState = true;

			auto& actorState = actorIt->second;
			actorState.appliedFitInputs = 0;
			RestoreActorWeightsLocked(a_actorID, actorState);
			RestoreActorIndicesLocked(a_actorID, actorState);
			RestoreCoWSkinPartitionsLocked(a_actorID, actorState);

			for (auto& [_, backup] : actorState.vertexBackups) {
				const bool wasModified = backup.isDeformed || backup.hasActiveDeformation;
				backup.hasActiveDeformation = false;
				backup.deformedPositions.clear();

				if (auto* baseMorph = backup.baseMorphRef.get();
				    baseMorph && baseMorph->vertexData &&
				    !backup.originalBaseMorphPositions.empty() &&
				    baseMorph->vertexCount == backup.originalBaseMorphPositions.size()) {
					std::memcpy(baseMorph->vertexData, backup.originalBaseMorphPositions.data(),
						backup.originalBaseMorphPositions.size() * sizeof(RE::NiPoint3));
				}

				auto* geom = backup.geomRef.get();
				auto* gd = backup.activeDataRef.get();
				const bool claimedByDhp = Interop::IsShapeClaimed(a_actorID, geom);
				if (wasModified && gd && gd->m_pkVertex && gd->m_usVertices == backup.vertexCount &&
				    backup.originalPositions.size() == backup.vertexCount) {
					const auto& toRestore = HairBase::PositionsToRestore(backup.originalPositions, backup.takenFit);
					// Always restore true pristine positions into the live buffer first so even a shared
					// CoW object held by DHP_LE immediately holds clean vanilla rest vertices.
					std::memcpy(gd->m_pkVertex, toRestore.data(),
						static_cast<std::size_t>(backup.vertexCount) * sizeof(RE::NiPoint3));
					gd->MarkMutableDirty(kDirtyVertexMask);
				}
				if (!claimedByDhp && backup.origSharedDataRef && geom && geom->m_spModelData == gd) {
					geom->SetModelData(backup.origSharedDataRef.get());
				}
				backup.isDeformed = false;
			}

			actorState.vertexBackups.clear();
			for (auto gIt = g_ownedGeomDataToActor.begin(); gIt != g_ownedGeomDataToActor.end();) {
				if (gIt->second == a_actorID) gIt = g_ownedGeomDataToActor.erase(gIt);
				else ++gIt;
			}
			RefreshActiveFaceNodeIndexLocked();
		}
		if (hadState) {
			Interop::BroadcastActorCleared(a_actorID, 0);
		}
	}

	namespace
	{
		std::uint64_t ComputeFitInputsHash(
			std::uint64_t                           a_sceneKey,
			const RE::BSFaceGenNiNode*              a_faceNode,
			const std::vector<RE::NiTriBasedGeom*>& a_hairGeoms) noexcept
		{
			FitHasher hasher;
			hasher.Value(a_sceneKey).Value(reinterpret_cast<std::uintptr_t>(a_faceNode));
			for (auto* geom : a_hairGeoms) {
				hasher.Value(reinterpret_cast<std::uintptr_t>(geom));
				if (geom) {
					const auto* gd = geom->m_spModelData;
					const auto* skinInst = geom->m_spSkinInstance;
					hasher.Value(reinterpret_cast<std::uintptr_t>(gd))
						.Value(gd ? gd->m_usVertices : std::uint16_t{ 0 })
						.Value(reinterpret_cast<std::uintptr_t>(skinInst ? skinInst->m_spSkinPartition : nullptr));
				}
			}
			return hasher.Finish();
		}

		bool IsAppliedFitIntactLocked(
			const ActorSolverState&                 a_state,
			const std::vector<RE::NiTriBasedGeom*>& a_hairGeoms)
		{
			for (auto* geom : a_hairGeoms) {
				if (!geom || IsCollisionProxyGeometry(geom)) {
					continue;
				}
				const auto it = a_state.vertexBackups.find(geom);
				if (it == a_state.vertexBackups.end() ||
				    it->second.geomRef.get() != geom ||
				    !geom->m_spModelData ||
				    it->second.activeDataRef.get() != geom->m_spModelData ||
				    it->second.vertexCount != geom->m_spModelData->m_usVertices) {
					return false;
				}
			}
			for (const auto& entry : a_state.weightBackups) {
				const auto* sp = entry.skinPartRef.get();
				if (!sp || !sp->m_pkPartitions || entry.partIndex >= sp->m_uiPartitions) {
					return false;
				}
				if (entry.expandedBonesPtr && sp->m_pkPartitions[entry.partIndex].m_pusBones != entry.expandedBonesPtr) {
					return false;
				}
			}
			for (const auto& entry : a_state.indexBackups) {
				if (const auto* sp = entry.skinPartRef.get()) {
					if (!sp->m_pkPartitions || entry.partIndex >= sp->m_uiPartitions) {
						return false;
					}
					if (entry.wasStrip && entry.allocatedListPtr &&
					    sp->m_pkPartitions[entry.partIndex].m_pusTriList != entry.allocatedListPtr) {
						return false;
					}
				}
			}
			for (const auto& entry : a_state.cowSkinPartitions) {
				const auto* geom = entry.geomRef.get();
				if (!geom || !geom->m_spSkinInstance ||
				    geom->m_spSkinInstance->m_spSkinPartition == entry.origSharedPartRef.get()) {
					return false;
				}
			}
			return true;
		}
	}

	SolveOutcome ApplyAntiClipping(
		RE::Actor*                              a_actor,
		RE::TESObjectARMO*                      a_headgear,
		RE::TESObjectARMO*                      a_circlet,
		RE::BSFaceGenNiNode*                    a_faceNode,
		const std::vector<RE::NiTriBasedGeom*>& a_hairGeoms,
		bool                                    a_isPreClassifiedHood,
		bool                                    a_forceOpenHelmet,
		bool                                    a_hasBodySlot)
	{
		const std::int32_t circletMode = a_circlet ? Settings::GetCircletMode() : 0;
		if (!a_actor || (!a_headgear && circletMode == 0) || a_hairGeoms.empty()) {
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
		AABB                  helmetAABB;
		bool                  helmetReshaped = false;
		std::vector<Triangle> helmetTris;
		if (a_headgear) {
			helmetTris = ExtractHelmetTrianglesInHeadSpace(a_actor, a_headgear, a_hasBodySlot, helmetAABB, helmetReshaped);
			if (helmetTris.empty()) {
				return SolveOutcome::kNoHelmetGeometry;
			}
		}
		AABB                  circletAABB;
		bool                  circletReshaped = false;
		std::vector<Triangle> circletTris;
		if (circletMode != 0) {
			circletTris = ExtractHelmetTrianglesInHeadSpace(a_actor, a_circlet, false, circletAABB, circletReshaped);
		}
		const bool hasHelmet = !helmetTris.empty();
		const bool hasCirclet = !circletTris.empty();
		if (!hasHelmet && !hasCirclet) {
			return SolveOutcome::kNoHelmetGeometry;
		}

		const std::int32_t hoodModeSetting = Settings::GetHoodHairMode();
		const bool         drapeHood = hasHelmet && !a_forceOpenHelmet && (helmetAABB.min.z < Settings::GetHoodDrapeThresholdZ());
		const bool         detectedAsHood = hasHelmet && !a_forceOpenHelmet && (a_isPreClassifiedHood || drapeHood);

		if (detectedAsHood && hoodModeSetting == 0) {
			return SolveOutcome::kDegradedToHidden;
		}

		const bool    activeHoodMode = detectedAsHood && (hoodModeSetting == 1);
		const float   rimFeatherHeight = activeHoodMode ? 0.0f : Settings::GetRimFeatherHeight();
		const float   rimSlopeFactor = activeHoodMode ? 0.0f : Settings::GetRimSlopeFactor();
		const bool    lockCoveredSmp = hasHelmet && (activeHoodMode ? !Settings::IsHoodHairPhysics() : Settings::IsLockCoveredSmpHair());
		const float   smpLockBlendDist = Settings::GetSmpLockBlendDistance();
		const bool    cullDeepCoveredSmp = hasHelmet && Settings::IsCullCoveredSmpHair();
		const float   coveredCullDepth = Settings::GetCoveredHairCullDepth();
		const float   circletFeatherHeight = Settings::GetCircletFeatherHeight();
		FitCacheStats cacheStats;

		const std::size_t totalHelmetTris = helmetTris.size();
		const std::size_t totalCircletTris = circletTris.size();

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

		const auto wholeHelmetBVH = helmetBVH;
		const bool lostOneSide = hasHelmet && !activeHoodMode && !headBVH.Empty() && HasLostOneSide(*helmetBVH, origin);
		bool       brokenHelmet = lostOneSide;
		if (hasHelmet && !activeHoodMode && !headBVH.Empty() &&
		    (lostOneSide || (helmetReshaped && IsArmorDestructionLoaded() && !HidesHead(a_actor, a_headgear)))) {
			const std::uint64_t cutKey = FitHasher().Value(helmetHash).Value(headHash).Value(origin).Finish();
			auto                cutShell = g_cutShellMemo.Find(cutKey);
			cacheStats.Count(cutShell != nullptr);
			if (!cutShell) {
				cutShell = g_cutShellMemo.Insert(cutKey, CutSunkenMetal(*helmetBVH, headBVH, origin));
			}
			brokenHelmet = lostOneSide || cutShell->holeArea > kMinHoleArea;
			if (debugLog) {
				logs::info("  [HairSolver] Metal under the skin: {:.1f} sq units, reshaped={}{}",
					cutShell->holeArea, helmetReshaped, brokenHelmet ? " — fitting without sunken metal" : "");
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
		const bool hideOutsideShell = hasHelmet && !activeHoodMode && Settings::IsHideHairOutsideHelmet();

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

		// Fast-path skip when the open-helmet fit already on this actor's hair has the exact same inputs and intact buffers.
		if (!activeHoodMode) {
			const std::uint64_t entryFitInputs = ComputeFitInputsHash(sceneKey, a_faceNode, a_hairGeoms);
			bool                fitInPlace = false;
			{
				std::scoped_lock lock(g_cacheMutex);
				if (auto it = g_actorStates.find(actorID); it != g_actorStates.end()) {
					fitInPlace = it->second.appliedFitInputs == entryFitInputs && IsAppliedFitIntactLocked(it->second, a_hairGeoms);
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

		// Restore prior weights & indices before re-solving
		{
			std::scoped_lock lock(g_cacheMutex);
			auto&            actorState = g_actorStates[actorID];
			actorState.faceNode = a_faceNode;
			actorState.appliedFitInputs = 0;
			RestoreActorWeightsLocked(actorID, actorState);
			RestoreActorIndicesLocked(actorID, actorState);
			RefreshActiveFaceNodeIndexLocked();
		}
		bool fitComplete = true;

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
				circletProfile = BuildCircletProfile(
					circletBVH,
					circletTris,
					headBVH,
					circletOrigin,
					circletMode == 2,
					circletFeatherHeight);
			}
			if (wantRimProfile || closeEarOpenings || easeAtOpenings) {
				coverGrid = SampleHelmetCoverGrid(bvh, origin, helmetAABB, (closeEarOpenings || easeAtOpenings) ? HelmetCoverGrid::kSphereRows : 0);
				HelmetCoverGrid wornGrid;
				if (easeAtOpenings) {
					wornGrid = brokenHelmet ? SampleHelmetCoverGrid(*wholeHelmetBVH, origin, helmetAABB, HelmetCoverGrid::kSphereRows) : coverGrid;
				}
				if (closeEarOpenings) {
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
			if (debugLog) {
				logs::info(
					"  [HairSolver:Circlet] Actor 0x{:08X} Circlet '{}' tris={} mode={} ({}) origin=({:.2f},{:.2f},{:.2f}) bandBins={}/{} rows={} feather={:.2f} | with helmet={} hood={}",
					actorID,
					SafeStr(a_circlet->fullName.GetFullName()),
					totalCircletTris,
					circletMode,
					circletMode == 2 ? "hair over circlet" : "circlet over hair",
					circletProfile.origin.x,
					circletProfile.origin.y,
					circletProfile.origin.z,
					circletProfile.bandBins,
					CircletProfile::kBins,
					circletProfile.rows,
					circletProfile.featherHeight,
					hasHelmet,
					activeHoodMode);
			}
		} else if (circletMode != 0 && debugLog) {
			logs::info(
				"  [HairSolver:Circlet] Actor 0x{:08X} Circlet '{}' has no head-skinned triangles (yet) — fitting without it",
				actorID,
				SafeStr(a_circlet->fullName.GetFullName()));
		}

		const HelmetCoverGrid* closedOpenings = (coverGrid.closedCells > 0 || !coverGrid.enclosed.empty()) ? &coverGrid : nullptr;
		FittedHairPositions    fittedHeadPos;
		PinnedHairVertices     pinnedVerts;
		const bool             keepCheckedVertices = a_actor->IsPlayerRef() && IsHairPositionerLoaded();

		// Prune stale backups for shapes no longer present on this actor
		{
			std::unordered_set<const RE::NiTriBasedGeom*> liveShapes(a_hairGeoms.begin(), a_hairGeoms.end());
			std::scoped_lock lock(g_cacheMutex);
			if (auto it = g_actorStates.find(actorID); it != g_actorStates.end()) {
				bool pruned = false;
				for (auto bIt = it->second.vertexBackups.begin(); bIt != it->second.vertexBackups.end();) {
					if (!liveShapes.contains(bIt->first)) {
						bIt = it->second.vertexBackups.erase(bIt);
						pruned = true;
					} else {
						++bIt;
					}
				}
				if (pruned) RefreshActiveFaceNodeIndexLocked();
			}
		}

		// Path 1: Unified vertex position push for ALL hair shapes (NiTriShape + NiTriStrips)
		for (auto* geom : a_hairGeoms) {
			if (!geom || IsCollisionProxyGeometry(geom)) continue;

			RE::NiTransform skinToHeadBone;
			if (!FindHeadBoneSkinToBone(geom, skinToHeadBone)) {
				fitComplete = false;
				continue;
			}
			const RE::NiTransform headBoneToSkin = RE::InvertTransform(skinToHeadBone);

			std::vector<RE::NiPoint3> originalPositions;
			std::uint16_t             vertCount = 0;
			{
				std::scoped_lock lock(g_cacheMutex);
				auto&            actorState = g_actorStates[actorID];
				actorState.faceNode = a_faceNode;
				HairVertexBackup* backup = EnsureVertexBackupLocked(actorID, actorState, geom);
				if (!backup) {
					fitComplete = false;
					continue;
				}
				vertCount = backup->vertexCount;
				originalPositions = backup->originalPositions;
			}

			const bool  isSmp = HasSmpPhysicsBones(geom);
			const float activeMargin = isSmp ? smpPushMargin : basePushMargin;
			const bool  needFittedHead = hideOutsideShell || circletProfile.valid;

			std::vector<std::uint16_t> shapeIndices;
			if (circletProfile.valid && vertCount > 0) {
				shapeIndices = CollectShapeTriangleIndices(geom, vertCount);
			}

			const std::uint64_t pushKey = FitHasher()
			                                  .Value(sceneKey)
			                                  .Value(std::uint32_t{ 0x48414952u })
			                                  .Value(skinToHeadBone)
			                                  .Value(isSmp)
			                                  .Value(needFittedHead)
			                                  .Vector(originalPositions)
			                                  .Vector(shapeIndices)
			                                  .Finish();
			auto       pushResult = g_hairPushMemo.Find(pushKey);
			const bool pushCached = pushResult != nullptr;
			cacheStats.Count(pushCached);
			if (!pushCached) {
				HairPushResult            r;
				r.solvedRaw = originalPositions;
				r.fittedHead.assign(needFittedHead ? vertCount : 0u, RE::NiPoint3{});
				std::vector<std::uint8_t> validHead(circletProfile.valid ? vertCount : 0u, 0u);
				std::vector<std::uint8_t> vertCirclet(circletProfile.valid ? vertCount : 0u, 0u);
				std::vector<float>        pushDists(vertCount, 0.0f);

				ParallelForRanges(vertCount, 1024, [&](std::size_t a_begin, std::size_t a_end) {
					for (std::size_t i = a_begin; i < a_end; ++i) {
						const RE::NiPoint3& raw = originalPositions[i];
						if (!std::isfinite(raw.x) || !std::isfinite(raw.y) || !std::isfinite(raw.z)) continue;
						const RE::NiPoint3 V = skinToHeadBone * raw;
						auto               push = EvaluateVertexPush(
							V, origin, bvh, headBVH, rimProfile, brokenEdge, closedOpenings,
							coverGrid, openingEdge, activeMargin, rimFeatherHeight, rimSlopeFactor);
						if (circletProfile.valid) {
							push = ApplyCircletFit(V, push, circletProfile, headBVH, bvh, activeMargin);
							validHead[i] = 1u;
						}
						if (needFittedHead) {
							r.fittedHead[i] = push.pushed ? push.newHeadPos : V;
						}
						if (push.pushed) {
							r.solvedRaw[i] = headBoneToSkin * push.newHeadPos;
							pushDists[i] = push.pushDist;
							if (circletProfile.valid && push.circlet) {
								vertCirclet[i] = 1u;
							}
						}
					}
				});

				if (circletProfile.valid && vertCount > 0) {
					const auto straddle = ApplyCircletTriangleClearance(
						circletProfile, headBVH, bvh, activeMargin, shapeIndices, r.fittedHead, validHead);
					if (straddle.adjustedCount > 0) {
						for (std::uint32_t i = 0; i < vertCount; ++i) {
							if (!straddle.adjusted[i]) {
								continue;
							}
							r.solvedRaw[i] = headBoneToSkin * r.fittedHead[i];
							vertCirclet[i] = 1u;
							const float d = RE::Length(r.fittedHead[i] - (skinToHeadBone * originalPositions[i]));
							pushDists[i] = (std::max)(pushDists[i], d);
						}
					}
				}

				for (std::uint32_t i = 0; i < vertCount; ++i) {
					if (pushDists[i] > 0.0f) {
						++r.pushedVerts;
						if (pushDists[i] > r.maxPushDist) {
							r.maxPushDist = pushDists[i];
							r.maxPushIdx = i;
						}
					}
					if (circletProfile.valid && vertCirclet[i]) {
						++r.circletVerts;
					}
				}

				const std::size_t resultBytes =
					(r.solvedRaw.size() + r.fittedHead.size()) * sizeof(RE::NiPoint3);
				pushResult = g_hairPushMemo.Insert(pushKey, std::move(r), resultBytes);
			}

			const std::uint32_t pushedVerts = pushResult->pushedVerts;
			const std::uint32_t circletVerts = pushResult->circletVerts;
			const std::uint32_t maxPushIdx = pushResult->maxPushIdx;
			const float         maxPushDist = pushResult->maxPushDist;

			if (hideOutsideShell && !pushResult->fittedHead.empty()) {
				fittedHeadPos[geom] = pushResult->fittedHead;
			}

			std::vector<std::uint32_t> pinned;
			std::uint32_t              sentinelIdx = maxPushIdx;
			std::vector<RE::NiPoint3>  finalPositions = pushResult->solvedRaw;
			if (keepCheckedVertices && !Interop::IsShapeClaimed(actorID, geom) && finalPositions.size() == vertCount && originalPositions.size() == vertCount) {
				constexpr float kMinStretch = 0.05f;
				const auto      checked = HairBase::CheckedVertices(vertCount);
				for (const auto v : checked) {
					if (RE::Length(finalPositions[v] - originalPositions[v]) > kMinStretch) {
						pinned.push_back(static_cast<std::uint32_t>(v));
					}
					finalPositions[v] = originalPositions[v];
				}
				if (std::find(checked.begin(), checked.end(), sentinelIdx) != checked.end()) {
					float best = 0.0f;
					for (std::uint32_t v = 0; v < vertCount; ++v) {
						const float d = RE::SqrLength(finalPositions[v] - originalPositions[v]);
						if (d > best && std::find(checked.begin(), checked.end(), v) == checked.end()) {
							best = d;
							sentinelIdx = v;
						}
					}
				}
			}

			if (!pinned.empty()) {
				pinnedVerts.emplace(geom, std::move(pinned));
			}

			{
				std::scoped_lock lock(g_cacheMutex);
				if (auto aIt = g_actorStates.find(actorID); aIt != g_actorStates.end()) {
					if (auto vIt = aIt->second.vertexBackups.find(geom); vIt != aIt->second.vertexBackups.end()) {
						auto* gd = vIt->second.activeDataRef.get();
						if (gd && gd->m_pkVertex && gd->m_usVertices == vertCount &&
						    finalPositions.size() == vertCount) {
							std::memcpy(gd->m_pkVertex, finalPositions.data(), static_cast<std::size_t>(vertCount) * sizeof(RE::NiPoint3));
							gd->MarkMutableDirty(kDirtyVertexMask);
							if (auto* baseMorph = vIt->second.baseMorphRef.get();
							    baseMorph && baseMorph->vertexData && baseMorph->vertexCount == vertCount) {
								std::memcpy(baseMorph->vertexData, finalPositions.data(),
									static_cast<std::size_t>(vertCount) * sizeof(RE::NiPoint3));
							}
							vIt->second.deformedPositions = finalPositions;
							vIt->second.sentinelIndex = sentinelIdx;
							vIt->second.isDeformed = (pushedVerts > 0);
							vIt->second.hasActiveDeformation = (pushedVerts > 0 && maxPushDist > 0.1f);
							vIt->second.originalChanged = false;
							RefreshActiveFaceNodeIndexLocked();
						}
					}
				}
			}

			// Protocol v2: broadcast fitted pose & interior pin mask to DynamicHairPhysics_LE
			if (Interop::IsInteropActive() && pushResult->solvedRaw.size() == vertCount) {
				Interop::PoseUpdateInput interopPose;
				interopPose.actorFormID = actorID;
				interopPose.headgearFormID = a_headgear ? a_headgear->formID : (a_circlet ? a_circlet->formID : 0u);
				interopPose.shape = geom;
				interopPose.shapeName = RE::GetNiName(geom);
				interopPose.vertexCount = vertCount;
				interopPose.isHoodMode = activeHoodMode;
				if (helmetAABB.IsValid()) {
					interopPose.hasHelmetShell = true;
					const RE::NiPoint3 c = helmetAABB.Centroid();
					interopPose.helmetShellCenter = { c.x, c.y, c.z };
					interopPose.helmetShellRadii = {
						(std::max)((helmetAABB.max.x - helmetAABB.min.x) * 0.5f, 1.0f),
						(std::max)((helmetAABB.max.y - helmetAABB.min.y) * 0.5f, 1.0f),
						(std::max)((helmetAABB.max.z - helmetAABB.min.z) * 0.5f, 1.0f)
					};
					interopPose.helmetRimMinZ = helmetAABB.min.z;
				}
				interopPose.fittedSkinPositions.resize(vertCount);
				interopPose.fittedHeadPositions.resize(vertCount);
				interopPose.interiorPinWeights.assign(vertCount, 0.0f);
				for (std::uint32_t i = 0; i < vertCount; ++i) {
					const RE::NiPoint3& sr = pushResult->solvedRaw[i];
					const RE::NiPoint3  fh = (pushResult->fittedHead.size() == vertCount)
					                             ? pushResult->fittedHead[i]
					                             : (skinToHeadBone * sr);
					interopPose.fittedSkinPositions[i] = { sr.x, sr.y, sr.z };
					interopPose.fittedHeadPositions[i] = { fh.x, fh.y, fh.z };
					const RE::NiPoint3& origPt = originalPositions[i];
					const float         dispSq = RE::SqrLength(sr - origPt);
					if (dispSq > 1e-4f) {
						interopPose.interiorPinWeights[i] = 1.0f;
					} else if (activeHoodMode && fh.z > -4.0f) {
						interopPose.interiorPinWeights[i] = 1.0f;
					}
				}
				Interop::BroadcastPoseUpdate(std::move(interopPose));
			}

			if (debugLog) {
				logs::info("  [HairSolver] '{}': pushed {}/{} verts (circlet={}) | margin={:.2f} (smp={}) | maxPush={:.3f}{}",
					SafeStr(RE::GetNiName(geom)), pushedVerts, vertCount, circletVerts, activeMargin, isSmp, maxPushDist,
					pushCached ? " [cached]" : "");
			}
		}

		// Path 2 & Path 3: Hood trim (with optional bHoodHairPhysics=false lock) OR Open-helmet SMP weight rim-lock + outside-shell / deep-cover trim
		if (activeHoodMode) {
			if (lockCoveredSmp) {
				ApplyCoveredSmpHairLockLE(
					actorID, a_hairGeoms, origin, bvh, closedOpenings, smpLockBlendDist, sceneKey, cacheStats, debugLog);
			}
			HairTrimParams hoodTrim;
			hoodTrim.mode = HairTrimMode::kHoodCut;
			hoodTrim.origin = origin;
			hoodTrim.pinnedVerts = pinnedVerts.empty() ? nullptr : &pinnedVerts;
			ApplyHairIndexBufferTrimLE(actorID, a_hairGeoms, hoodTrim, debugLog);
		} else {
			if (lockCoveredSmp) {
				if (!ApplyCoveredSmpHairLockLE(
					    actorID, a_hairGeoms, origin, bvh, closedOpenings, smpLockBlendDist, sceneKey, cacheStats, debugLog)) {
					fitComplete = false;
				}
			}
			if (hideOutsideShell || cullDeepCoveredSmp || !pinnedVerts.empty()) {
				HairTrimParams coverTrim;
				coverTrim.mode = HairTrimMode::kOpenHelmet;
				coverTrim.origin = origin;
				coverTrim.helmetBVH = &bvh;
				coverTrim.headBVH = &headBVH;
				coverTrim.brokenEdge = &brokenEdge;
				coverTrim.keepHairInOpenings = brokenHelmet || (helmetReshaped && IsArmorDestructionLoaded());
				coverTrim.hideOutsideShell = hideOutsideShell;
				coverTrim.fittedHeadPos = &fittedHeadPos;
				coverTrim.pinnedVerts = pinnedVerts.empty() ? nullptr : &pinnedVerts;
				coverTrim.cullDeepCoveredSmp = cullDeepCoveredSmp;
				coverTrim.coveredCullDepth = coveredCullDepth;
				coverTrim.sceneKey = sceneKey;
				coverTrim.cacheStats = &cacheStats;
				if (!ApplyHairIndexBufferTrimLE(actorID, a_hairGeoms, coverTrim, debugLog)) {
					fitComplete = false;
				}
			}
			if (fitComplete) {
				// Compute after CoW swaps have settled so the next solve's entry hash matches the live buffers.
				const std::uint64_t appliedInputs = ComputeFitInputsHash(sceneKey, a_faceNode, a_hairGeoms);
				std::scoped_lock    lock(g_cacheMutex);
				if (auto it = g_actorStates.find(actorID); it != g_actorStates.end()) {
					it->second.appliedFitInputs = appliedInputs;
				}
			}
		}

		if (debugLog) {
			const double solveMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - startTime).count();
			logs::info(
				"  [HairSolver] Solve complete for 0x{:08X} in {:.2f} ms (helmetTris={}, circletTris={}, headTris={} | fit cache: {} hit(s), {} miss(es))",
				actorID, solveMs, totalHelmetTris, totalCircletTris, headTriCount, cacheStats.hits, cacheStats.misses);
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
		for (const auto& [geomPtr, backup] : state.vertexBackups) {
			if (backup.originalChanged) {
				return true;
			}
			if (backup.geomRef.get() == geomPtr && geomPtr && geomPtr->m_spModelData != backup.activeDataRef.get()) {
				return true;
			}
		}
		for (const auto& entry : state.cowSkinPartitions) {
			const auto* geom = entry.geomRef.get();
			if (!geom || !geom->m_spSkinInstance ||
			    geom->m_spSkinInstance->m_spSkinPartition == entry.origSharedPartRef.get()) {
				return true;
			}
		}
		return false;
	}

	void ReapplyIfOverwritten(
		const char*          a_source,
		RE::BSFaceGenNiNode* a_faceNode,
		bool                 a_checkDismember)
	{
		if (!Settings::IsEnabled() || g_activeDeformationCount.load(std::memory_order_acquire) == 0 || !a_faceNode) {
			return;
		}

		std::vector<const RE::NiTriBasedGeom*> movedShapes;
		{
			std::shared_lock lock(g_cacheMutex);
			const auto       faceIt = g_activeFaceNodeToActor.find(a_faceNode);
			if (faceIt == g_activeFaceNodeToActor.end()) return;

			const auto actorIt = g_actorStates.find(faceIt->second);
			if (actorIt == g_actorStates.end()) return;

			for (const auto& [geomPtr, backup] : actorIt->second.vertexBackups) {
				if (!backup.hasActiveDeformation || !backup.geomRef || backup.geomRef.get() != geomPtr ||
				    backup.deformedPositions.size() != backup.vertexCount || backup.sentinelIndex >= backup.vertexCount) {
					continue;
				}
				if (!IsAttachedUnderNode(a_faceNode, geomPtr)) continue;

				auto* gd = backup.activeDataRef.get();
				// Protocol v2: if DHP_LE has claimed this shape, never fight its loose-strand physics writes.
				if (!Interop::IsShapeClaimed(faceIt->second, geomPtr) &&
				    !backup.originalChanged &&
				    gd && gd->m_pkVertex && gd->m_usVertices == backup.vertexCount) {
					constexpr float kSameDistSq = HairBase::kSameVertex * HairBase::kSameVertex;
					float           distSq = RE::SqrLength(gd->m_pkVertex[backup.sentinelIndex] - backup.deformedPositions[backup.sentinelIndex]);
					for (const auto v : HairBase::CheckedVertices(backup.vertexCount)) {
						distSq = (std::max)(distSq, RE::SqrLength(gd->m_pkVertex[v] - backup.deformedPositions[v]));
					}

					bool isOriginal = distSq > kSameDistSq;
					const std::size_t step = (std::max)(std::size_t{ 1 }, static_cast<std::size_t>(backup.vertexCount) / 16u);
					for (std::size_t v = 0; isOriginal && v < backup.vertexCount; v += step) {
						isOriginal = RE::SqrLength(gd->m_pkVertex[v] - backup.originalPositions[v]) <= kSameDistSq;
					}

					if (distSq > kSameDistSq && !isOriginal) {
						movedShapes.push_back(geomPtr);
					} else if (isOriginal) {
						std::memcpy(gd->m_pkVertex, backup.deformedPositions.data(),
							static_cast<std::size_t>(backup.vertexCount) * sizeof(RE::NiPoint3));
						gd->MarkMutableDirty(kDirtyVertexMask);
						if (Settings::IsDebugLogging()) {
							const long count = ::InterlockedIncrement(&backup.reapplyCount);
							if (count == 1 || (count % 120) == 0) {
								logs::info("[SentinelReapply] source='{}' shape='{}' re-applied {} deformed verts (total={})",
									a_source ? a_source : "", backup.shapeName, backup.vertexCount, count);
							}
						}
					}
				}

				if (a_checkDismember) {
					auto* geom = const_cast<RE::NiTriBasedGeom*>(geomPtr);
					if (auto* dismember = RE::AsBSDismemberSkinInstance(geom->m_spSkinInstance)) {
						if (dismember->partitions && dismember->numPartitions > 0 && dismember->numPartitions < 256) {
							for (std::uint32_t i = 0; i < dismember->numPartitions; ++i) {
								if (!dismember->partitions[i].visible) {
									dismember->UpdateDismemberPartion(dismember->partitions[i].slot, true);
									if (!dismember->partitions[i].visible) {
										dismember->partitions[i].visible = 1;
										dismember->unk40 = true;
									}
								}
							}
						}
					}
					if (RE::GetAppCulled(geom)) {
						RE::SetAppCulled(geom, false);
					}
					int depth = 0;
					for (auto* p = geom->m_parent; p && depth < 4; p = p->m_parent, ++depth) {
						if (p == a_faceNode || RE::IsFaceGenNode(p)) break;
						if (RE::GetAppCulled(p)) RE::SetAppCulled(p, false);
					}
				}
			}
		}

		if (!movedShapes.empty()) {
			std::scoped_lock lock(g_cacheMutex);
			const auto       faceIt = g_activeFaceNodeToActor.find(a_faceNode);
			const auto       actorIt = faceIt != g_activeFaceNodeToActor.end() ? g_actorStates.find(faceIt->second) : g_actorStates.end();
			for (const auto* geomKey : movedShapes) {
				if (actorIt == g_actorStates.end()) break;
				const auto it = actorIt->second.vertexBackups.find(geomKey);
				if (it == actorIt->second.vertexBackups.end() || it->second.originalChanged || it->second.geomRef.get() != geomKey) {
					continue;
				}
				auto&      backup = it->second;
				auto*      geom = backup.geomRef.get();
				const auto contents = InspectVertexBufferLocked(backup, geom);
				if (contents != HairBase::BufferContents::kSameOriginal && contents != HairBase::BufferContents::kUnknown) {
					continue;
				}
				if (auto* gd = backup.activeDataRef.get(); gd && gd->m_pkVertex && gd->m_usVertices == backup.vertexCount) {
					std::memcpy(gd->m_pkVertex, backup.deformedPositions.data(),
						static_cast<std::size_t>(backup.vertexCount) * sizeof(RE::NiPoint3));
					gd->MarkMutableDirty(kDirtyVertexMask);
					if (Settings::IsDebugLogging()) {
						const long count = ::InterlockedIncrement(&backup.reapplyCount);
						if (count == 1 || (count % 120) == 0) {
							logs::info("[SentinelReapply] source='{}' shape='{}' re-applied {} deformed verts (total={})",
								a_source ? a_source : "", backup.shapeName, backup.vertexCount, count);
						}
					}
				}
			}
		}
	}
}
