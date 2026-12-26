// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 hasaryo (Skyrim LE backport)

#include "pch.h"
#include "HeadgearInspector.h"
#include "HeadgearAppearanceGuard.h"
#include "HairSolver.h"
#include "Settings.h"

#include <ranges>

namespace DynamicHelmetHair
{
	namespace
	{
		using Slot = RE::BIPED_MODEL::BipedObjectSlot;

		constexpr std::uint32_t kSlotHead     = static_cast<std::uint32_t>(Slot::kHead);     // 1 << 0 (slot 30)
		constexpr std::uint32_t kSlotHair     = static_cast<std::uint32_t>(Slot::kHair);     // 1 << 1 (slot 31)
		constexpr std::uint32_t kSlotBody     = static_cast<std::uint32_t>(Slot::kBody);     // 1 << 2 (slot 32)
		constexpr std::uint32_t kSlotLongHair = static_cast<std::uint32_t>(Slot::kLongHair); // 1 << 11 (slot 41)
		constexpr std::uint32_t kSlotCirclet  = static_cast<std::uint32_t>(Slot::kCirclet);  // 1 << 12 (slot 42)

		constexpr std::uint32_t kHeadSlotMaskBits = kSlotHead | kSlotHair | kSlotLongHair | kSlotCirclet;

		// BipedAnim::objects[] indices matching Skyrim LE biped slots
		constexpr std::uint32_t kBipIdxHead     = 0;
		constexpr std::uint32_t kBipIdxHair     = 1;
		constexpr std::uint32_t kBipIdxLongHair = 11;
		constexpr std::uint32_t kBipIdxCirclet  = 12;

		// TESRace::data.flags bit 1 = kFaceGenHead (bit 0 = kPlayable, bit 2 = kChild)
		constexpr std::uint32_t kRaceFlagFaceGenHead = 0x00000002u;

		std::atomic<bool> g_updatePending{ false };
		std::atomic<bool> g_clearCachePending{ false };

		// Helmet 3D streaming retry constants
		constexpr std::uint32_t kMaxHelmetRetries = 20;
		constexpr double        kRetryIntervalMs = 25.0;

		// Hair-attach wait constants
		constexpr std::uint32_t kMaxHairAttachPolls = 50;
		constexpr double        kHairAttachPollIntervalMs = 200.0;

		// NPC performance & throttle constants
		constexpr std::size_t kMaxNPCsPerFrame = 2;
		constexpr double      kMaxNPCFrameBudgetMs = 2.0;
		constexpr std::size_t kMaxNPCQueueSize = 256;
		constexpr double      kNPCMaintenanceIntervalMs = 500.0;
		constexpr double      kNPCDiscoveryIntervalMs = 1500.0;

		// Least time between two player re-fits caused only by a change of the helmet's mesh (see
		// Headgear3DFingerprint), so blows in quick succession do not each cost a solve.
		constexpr double        kMinMeshRefitIntervalMs = 250.0;
		constexpr std::uint32_t kMaxHairRefitsInARow = 120;
		constexpr double        kSlowHairRefitIntervalMs = 1000.0;
		constexpr double        kHairRefitPauseMs = 2000.0;

		// 1-second physics bone transform probe state (bDebugLogging only)
		struct SmpProbeState
		{
			std::string                           stateLabel;
			std::string                           shapeName;
			std::string                           boneName;
			std::chrono::steady_clock::time_point startTime{};
			std::chrono::steady_clock::time_point lastSampleTime{};
			RE::NiPoint3                          startWorldPos{};
			RE::NiPoint3                          startRelHeadPos{};
			RE::NiPoint3                          prevRelHeadPos{};
			float                                 maxDeltaRelHead{ 0.0f };
			float                                 maxDeltaWorld{ 0.0f };
			std::uint32_t                         frames{ 0 };
			std::uint32_t                         movingFrames{ 0 };
			bool                                  anchored{ false };
		};

		std::mutex        g_smpProbeMutex;
		std::atomic<bool> g_smpProbeActive{ false };
		SmpProbeState     g_smpProbe{};

		struct DismemberBackupRecord
		{
			RE::NiRefPtr<RE::NiTriBasedGeom> geom;
			std::vector<bool>                origPartitionVisible;
			bool                             origUnk40{ false };
		};

		// What a hair fit was built from: the headgear's objects (hash) and the mesh they draw (meshHash).
		// Separate because Weapon and Armor Destruction / runtime mesh editors mutate the worn helmet in place.
		struct Headgear3DFingerprint
		{
			std::uint64_t hash{ 0 };
			std::uint64_t meshHash{ 0 };
			std::uint32_t triangles{ 0 };
			bool          hasVisibleClone{ false };

			[[nodiscard]] bool SameObjects(const Headgear3DFingerprint& a_other) const noexcept { return hash == a_other.hash; }
			[[nodiscard]] bool SameMesh(const Headgear3DFingerprint& a_other) const noexcept
			{
				return !hasVisibleClone || meshHash == a_other.meshHash;
			}
		};

		struct ActorTrackState
		{
			bool                                         openHeadgearActive{ false };
			std::vector<RE::NiRefPtr<RE::NiTriBasedGeom>> trackedHairGeoms;
			std::vector<RE::NiRefPtr<RE::NiAVObject>>    unculledNodesByUs;
			std::vector<DismemberBackupRecord>           dismemberBackups;
			std::vector<RE::NiRefPtr<RE::NiTriBasedGeom>> hoodCulledAccessories;

			bool                                  retryActive{ false };
			RE::FormID                            retryHeadgearFormID{ 0 };
			std::uint32_t                         retryAttempts{ 0 };
			std::chrono::steady_clock::time_point lastRetryTime{};

			bool                                  hairWaitActive{ false };
			RE::FormID                            hairWaitHeadgearFormID{ 0 };
			std::uint32_t                         hairWaitPolls{ 0 };
			std::chrono::steady_clock::time_point hairWaitLastPollTime{};

			RE::FormID                            activeHeadgearFormID{ 0 };  // the helmet/hood, or the circlet worn alone
			RE::FormID                            activeCircletFormID{ 0 };   // circlet fitted along with it (iCircletMode)
			Headgear3DFingerprint                 activeHeadgear3DFingerprint{};  // ComputeFitFingerprint of both
			bool                                  headgearHiddenByExternalMod{ false };
		};

		std::mutex                                      g_trackerMutex;
		std::unordered_map<RE::FormID, ActorTrackState> g_actorTrackers;

		std::mutex                     g_npcQueueMutex;
		std::deque<RE::FormID>         g_npcPendingQueue;
		std::unordered_set<RE::FormID> g_npcPendingSet;

		std::chrono::steady_clock::time_point g_lastNPCMaintenanceTime{};
		std::chrono::steady_clock::time_point g_lastNPCDiscoveryTime{};
		std::chrono::steady_clock::time_point g_lastPlayerMeshRefitTime{};
		std::chrono::steady_clock::time_point g_lastPlayerHairRefitTime{};
		std::uint32_t                         g_playerHairRefitsInARow{ 0 };

		// Player tick only (main thread). True when a re-fit may run now; counts it.
		bool TakePlayerHairRefitTurn(std::chrono::steady_clock::time_point a_now)
		{
			const double sinceLastMs = std::chrono::duration<double, std::milli>(a_now - g_lastPlayerHairRefitTime).count();
			if (sinceLastMs >= kHairRefitPauseMs) {
				g_playerHairRefitsInARow = 0;
			} else if (g_playerHairRefitsInARow >= kMaxHairRefitsInARow && sinceLastMs < kSlowHairRefitIntervalMs) {
				return false;
			}
			if (++g_playerHairRefitsInARow == kMaxHairRefitsInARow) {
				logs::warn("[HairMonitor] Another mod keeps changing the player's hair; fitting it at most once a second until it stops");
			}
			g_lastPlayerHairRefitTime = a_now;
			return true;
		}

		const char* SafeStr(const char* a_str) noexcept
		{
			return (a_str && a_str[0] != '\0') ? a_str : "<unnamed>";
		}

		bool ContainsCaseInsensitive(std::string_view a_haystack, std::string_view a_needle)
		{
			if (a_needle.empty() || a_haystack.size() < a_needle.size()) {
				return false;
			}
			const auto it = std::search(
				a_haystack.begin(), a_haystack.end(),
				a_needle.begin(), a_needle.end(),
				[](char a_c1, char a_c2) {
					return std::tolower(static_cast<unsigned char>(a_c1)) ==
					       std::tolower(static_cast<unsigned char>(a_c2));
				});
			return it != a_haystack.end();
		}

		bool HasAnySubstring(std::string_view a_text, std::span<const std::string_view> a_needles)
		{
			if (a_text.empty()) {
				return false;
			}
			for (const auto needle : a_needles) {
				if (ContainsCaseInsensitive(a_text, needle)) {
					return true;
				}
			}
			return false;
		}

		void EnqueueNPCUpdate(RE::FormID a_actorID)
		{
			if (a_actorID == 0 || a_actorID == 0x14u) {
				return;
			}
			std::scoped_lock lock(g_npcQueueMutex);
			if (g_npcPendingSet.size() >= kMaxNPCQueueSize || !g_npcPendingSet.insert(a_actorID).second) {
				return;
			}
			g_npcPendingQueue.push_back(a_actorID);
		}

		void ClearNPCQueue()
		{
			std::scoped_lock lock(g_npcQueueMutex);
			g_npcPendingQueue.clear();
			g_npcPendingSet.clear();
		}

		void RecordUnculledNode(ActorTrackState& a_track, RE::NiAVObject* a_node)
		{
			if (!a_node) {
				return;
			}
			for (const auto& existing : a_track.unculledNodesByUs) {
				if (existing.get() == a_node) {
					return;
				}
			}
			a_track.unculledNodesByUs.emplace_back(a_node);
		}

		void RecordDismemberBackup(
			ActorTrackState&                   a_track,
			RE::NiTriBasedGeom*                a_geom,
			const RE::BSDismemberSkinInstance* a_dismember)
		{
			if (!a_geom || !a_dismember || !a_dismember->partitions ||
			    a_dismember->numPartitions == 0 || a_dismember->numPartitions >= 256) {
				return;
			}
			for (const auto& existing : a_track.dismemberBackups) {
				if (existing.geom.get() == a_geom) {
					return;
				}
			}
			DismemberBackupRecord rec;
			rec.geom.reset(a_geom);
			rec.origUnk40 = a_dismember->unk40;
			rec.origPartitionVisible.reserve(a_dismember->numPartitions);
			for (std::uint32_t i = 0; i < a_dismember->numPartitions; ++i) {
				rec.origPartitionVisible.push_back(a_dismember->partitions[i].visible != 0);
			}
			a_track.dismemberBackups.push_back(std::move(rec));
		}

		void ClearUnhiddenRecords(ActorTrackState& a_track) noexcept
		{
			a_track.unculledNodesByUs.clear();
			a_track.dismemberBackups.clear();
		}

		void RecordHoodCulledAccessory(ActorTrackState& a_track, RE::NiTriBasedGeom* a_geom)
		{
			if (!a_geom) {
				return;
			}
			for (const auto& existing : a_track.hoodCulledAccessories) {
				if (existing.get() == a_geom) {
					return;
				}
			}
			a_track.hoodCulledAccessories.emplace_back(a_geom);
		}

		void RestoreHoodCulledAccessories(ActorTrackState& a_track)
		{
			std::uint32_t restored = 0;
			for (const auto& geomPtr : a_track.hoodCulledAccessories) {
				if (geomPtr && RE::GetAppCulled(geomPtr.get())) {
					RE::SetAppCulled(geomPtr.get(), false);
					++restored;
				}
			}
			if (restored > 0 && Settings::IsDebugLogging()) {
				logs::info("  [HoodMode] Restored {} culled hair accessory shape(s)", restored);
			}
			a_track.hoodCulledAccessories.clear();
		}

		void ClearHoodCulledAccessories(ActorTrackState& a_track) noexcept
		{
			a_track.hoodCulledAccessories.clear();
		}

		void CollectSceneObjects(RE::NiAVObject* a_object, std::unordered_set<const RE::NiAVObject*>& a_out, std::uint32_t a_depth = 0)
		{
			if (!a_object || a_depth > 128 || !a_out.insert(a_object).second) {
				return;
			}
			if (auto* node = RE::AsNiNode(a_object)) {
				if (node->m_children.m_data && node->m_children.m_arrayBufLen > 0) {
					const std::uint16_t count = std::min<std::uint16_t>(node->m_children.m_arrayBufLen, 4096);
					for (std::uint16_t i = 0; i < count; ++i) {
						if (auto* child = node->m_children.m_data[i]) {
							CollectSceneObjects(child, a_out, a_depth + 1);
						}
					}
				}
			}
		}

		// Drops the records of hair objects that are no longer part of the actor's 3D. Other mods can rebuild an actor's
		// 3D every few seconds while the helmet stays on; each rebuild brings new hair objects, and the records of the old
		// ones (with their references) piled up until the helmet came off, keeping every old hair mesh and its GPU buffers
		// alive. Call with the hair geometries found in the current 3D.
		std::size_t PruneDetachedHairRecords(
			ActorTrackState&                        a_track,
			RE::Actor*                              a_actor,
			const std::vector<RE::NiTriBasedGeom*>& a_currentHairGeoms)
		{
			if (!a_actor || a_currentHairGeoms.empty() ||
			    (a_track.unculledNodesByUs.empty() && a_track.dismemberBackups.empty() && a_track.hoodCulledAccessories.empty())) {
				return 0;
			}

			// Usually every record is one of the current hair geometries or a parent of one (see UnhideHairGeometry).
			std::unordered_set<const RE::NiAVObject*> current;
			for (auto* geom : a_currentHairGeoms) {
				int depth = 0;
				for (const RE::NiAVObject* obj = geom; obj && depth < 6; obj = obj->m_parent, ++depth) {
					current.insert(obj);
				}
			}
			const bool allCurrent =
				std::ranges::all_of(a_track.unculledNodesByUs, [&](const auto& a_ptr) { return current.contains(a_ptr.get()); }) &&
				std::ranges::all_of(a_track.dismemberBackups, [&](const auto& a_rec) { return current.contains(a_rec.geom.get()); }) &&
				std::ranges::all_of(a_track.hoodCulledAccessories, [&](const auto& a_ptr) { return current.contains(a_ptr.get()); });
			if (allCurrent) {
				return 0;
			}

			// Otherwise keep whatever is still attached anywhere in the actor's 3D; only the rest is gone for good.
			std::unordered_set<const RE::NiAVObject*> attached;
			auto* root3P = RE::ActorGet3D(a_actor, false);
			auto* root1P = RE::ActorGet3D(a_actor, true);
			CollectSceneObjects(root3P, attached);
			if (root1P != root3P) {
				CollectSceneObjects(root1P, attached);
			}
			if (attached.empty()) {
				return 0;
			}

			std::size_t pruned = 0;
			pruned += std::erase_if(a_track.unculledNodesByUs, [&](const auto& a_ptr) { return !attached.contains(a_ptr.get()); });
			pruned += std::erase_if(a_track.dismemberBackups, [&](const auto& a_rec) { return !attached.contains(a_rec.geom.get()); });
			pruned += std::erase_if(a_track.hoodCulledAccessories, [&](const auto& a_ptr) { return !attached.contains(a_ptr.get()); });
			return pruned;
		}

		bool ShouldKeepCulledAsHoodAccessory(RE::NiTriBasedGeom* a_geom, bool a_inHoodMode)
		{
			return a_inHoodMode && a_geom && !HairSolver::HasHeadBone(a_geom);
		}

		void ClearTrackedHairGeoms(ActorTrackState& a_track) noexcept
		{
			a_track.openHeadgearActive = false;
			a_track.trackedHairGeoms.clear();
		}

		void CancelHelmetRetry(ActorTrackState& a_track) noexcept
		{
			a_track.retryActive = false;
			a_track.retryHeadgearFormID = 0;
			a_track.retryAttempts = 0;
		}

		std::uint32_t CancelHairAttachWait(ActorTrackState& a_track) noexcept
		{
			const std::uint32_t polls = a_track.hairWaitActive ? a_track.hairWaitPolls : 0;
			a_track.hairWaitActive = false;
			a_track.hairWaitHeadgearFormID = 0;
			a_track.hairWaitPolls = 0;
			return polls;
		}

		bool ArmHairAttachWait(ActorTrackState& a_track, RE::FormID a_headgearFormID) noexcept
		{
			if (a_track.hairWaitActive && a_track.hairWaitHeadgearFormID == a_headgearFormID) {
				return false;
			}
			a_track.hairWaitActive = true;
			a_track.hairWaitHeadgearFormID = a_headgearFormID;
			a_track.hairWaitPolls = 0;
			a_track.hairWaitLastPollTime = std::chrono::steady_clock::now();
			return true;
		}

		Headgear3DFingerprint ComputeHeadgear3DFingerprint(RE::Actor* a_actor, RE::TESObjectARMO* a_headgear)
		{
			Headgear3DFingerprint result;
			if (!a_actor || !a_headgear) {
				return result;
			}
			auto* biped = RE::ActorGetBiped(a_actor, false);
			if (!biped) {
				return result;
			}

			std::uint64_t hash = 0xcbf29ce484222325ULL;
			auto mix = [&](std::uint64_t a_val) {
				hash ^= a_val;
				hash *= 0x100000001b3ULL;
			};
			std::uint64_t meshHash = 0xcbf29ce484222325ULL;
			auto mixMesh = [&](std::uint64_t a_val) {
				meshHash ^= a_val;
				meshHash *= 0x100000001b3ULL;
			};
			const RE::NiAVObject* lastClone = nullptr;

			for (std::uint32_t i = 0; i < RE::BipedAnim::kEditorTotal; ++i) {
				const auto& bipObj = biped->objects[i];
				if (bipObj.item != a_headgear) {
					continue;
				}
				auto*      clone = bipObj.partClone.get();
				const bool visible = (clone != nullptr) && !RE::GetAppCulled(clone);
				if (visible) {
					result.hasVisibleClone = true;
				}
				mix(i);
				mix(reinterpret_cast<std::uintptr_t>(bipObj.addon));
				mix(reinterpret_cast<std::uintptr_t>(clone));
				mix(static_cast<std::uint64_t>(visible));

				if (!clone || clone == lastClone) {
					continue;
				}
				lastClone = clone;
				RE::TraverseScenegraphGeometries(clone, [&](RE::NiTriBasedGeom* a_geom) {
					if (!a_geom) return;
					const auto* gd = a_geom->m_spModelData;
					const auto* skinInst = a_geom->m_spSkinInstance;
					const auto* skinPart = skinInst ? skinInst->m_spSkinPartition : nullptr;
					if (skinPart && skinPart->m_pkPartitions && skinPart->m_uiPartitions > 0) {
						mixMesh(reinterpret_cast<std::uintptr_t>(skinPart));
						const std::uint32_t numParts = (std::min)(skinPart->m_uiPartitions, 256u);
						for (std::uint32_t p = 0; p < numParts; ++p) {
							mixMesh(skinPart->m_pkPartitions[p].m_usTriangles);
							mixMesh(skinPart->m_pkPartitions[p].m_usVertices);
							result.triangles += skinPart->m_pkPartitions[p].m_usTriangles;
						}
					}
					if (gd && gd->m_pkVertex && gd->m_usVertices > 0) {
						mixMesh(reinterpret_cast<std::uintptr_t>(gd));
						mixMesh(gd->m_usVertices);
						const std::uint32_t lastVertex = gd->m_usVertices - 1u;
						for (const std::uint32_t v : { 0u, lastVertex / 2u, lastVertex }) {
							std::array<std::uint32_t, 3> words{};
							std::memcpy(words.data(), &gd->m_pkVertex[v], sizeof(words));
							for (const auto w : words) {
								mixMesh(w);
							}
						}
					}
				});
			}

			result.hash = hash;
			result.meshHash = meshHash;
			return result;
		}

		// Fingerprint of the 3D a hair fit was built from: the helmet or hood and, when fitted too, the circlet.
		Headgear3DFingerprint ComputeFitFingerprint(RE::Actor* a_actor, RE::TESObjectARMO* a_headgear, RE::TESObjectARMO* a_circlet)
		{
			if (!a_headgear) {
				a_headgear = a_circlet;
				a_circlet = nullptr;
			}
			auto fp = ComputeHeadgear3DFingerprint(a_actor, a_headgear);
			if (a_circlet && a_circlet != a_headgear) {
				const auto circletFp = ComputeHeadgear3DFingerprint(a_actor, a_circlet);
				fp.hash ^= circletFp.hash * 0x9E3779B97F4A7C15ULL;
				fp.meshHash ^= circletFp.meshHash * 0x9E3779B97F4A7C15ULL;
				fp.triangles += circletFp.triangles;
				fp.hasVisibleClone = fp.hasVisibleClone || circletFp.hasVisibleClone;
			}
			return fp;
		}

		Headgear3DFingerprint ComputeTrackedFitFingerprint(RE::Actor* a_actor, RE::TESObjectARMO* a_gear, RE::FormID a_circletID)
		{
			auto* circlet = a_circletID != 0 ? RE::TESForm::LookupByID<RE::TESObjectARMO>(a_circletID) : nullptr;
			return ComputeFitFingerprint(a_actor, a_gear, circlet);
		}

		void LogHeadgear3DChange(RE::FormID a_actorID, const Headgear3DFingerprint& a_from, const Headgear3DFingerprint& a_to)
		{
			if (!Settings::IsDebugLogging()) {
				return;
			}
			if (a_to.SameObjects(a_from)) {
				logs::info(
					"[Biped3DMonitor] Actor 0x{:08X} headgear mesh changed on the same objects ({} -> {} triangles) — refreshing",
					a_actorID, a_from.triangles, a_to.triangles);
			} else {
				logs::info(
					"[Biped3DMonitor] Actor 0x{:08X} headgear 3D changed (0x{:016X} -> 0x{:016X}) — refreshing",
					a_actorID, a_from.hash, a_to.hash);
			}
		}

		bool HeadgearAppearanceReplaced(RE::Actor* a_actor, RE::TESObjectARMO* a_armor)
		{
			if (!a_actor || !a_armor) {
				return false;
			}
			auto* biped = RE::ActorGetBiped(a_actor, false);
			if (!biped) {
				return false;
			}
			return Compatibility::AppearanceReplaced(
				biped->objects,
				a_armor,
				[a_armor](const RE::TESObjectARMA* a_addon) {
					for (const auto* owned : a_armor->armorAddons) {
						if (owned == a_addon) {
							return true;
						}
					}
					return false;
				});
		}

		bool HasHairDismemberSlot(RE::NiTriBasedGeom* a_geom)
		{
			if (!a_geom) {
				return false;
			}
			auto* dismember = RE::AsBSDismemberSkinInstance(a_geom->m_spSkinInstance);
			if (!dismember || !dismember->partitions ||
			    dismember->numPartitions == 0 || dismember->numPartitions >= 256) {
				return false;
			}
			for (std::uint32_t i = 0; i < dismember->numPartitions; ++i) {
				const std::uint16_t slot = dismember->partitions[i].slot;
				if (slot == 31 || slot == 41 || slot == 131 || slot == 141) {
					return true;
				}
			}
			return false;
		}

		std::string FormatDismemberSlots(RE::NiTriBasedGeom* a_geom)
		{
			if (!a_geom) {
				return "none";
			}
			auto* dismember = RE::AsBSDismemberSkinInstance(a_geom->m_spSkinInstance);
			if (!dismember || !dismember->partitions ||
			    dismember->numPartitions == 0 || dismember->numPartitions >= 256) {
				return "none";
			}
			std::string out;
			for (std::uint32_t i = 0; i < dismember->numPartitions; ++i) {
				if (i > 0) {
					out += ", ";
				}
				out += std::format("{}(vis={})", dismember->partitions[i].slot, dismember->partitions[i].visible ? 1 : 0);
			}
			return out;
		}

		std::string FormatExtraDataNames(const RE::NiAVObject* a_obj, bool* a_outHasHdt = nullptr)
		{
			if (a_outHasHdt) {
				*a_outHasHdt = false;
			}
			if (!a_obj) {
				return "none";
			}
			const std::uint16_t count = (a_obj->m_extraData ? a_obj->m_extraDataLen : std::uint16_t{ 0 });
			if (count == 0) {
				return "none";
			}
			std::string out;
			for (std::uint16_t i = 0; i < count; ++i) {
				auto* ed = (a_obj->m_extraData && i < a_obj->m_extraDataLen ? a_obj->m_extraData[i] : nullptr);
				if (!ed) {
					continue;
				}
				if (!out.empty()) {
					out += ", ";
				}
				const char* edName = SafeStr(ed->GetName());
				if (a_outHasHdt && ContainsCaseInsensitive(edName, "HDT")) {
					*a_outHasHdt = true;
				}
				if (RE::IsNiKindOf(ed->GetRTTI(), reinterpret_cast<const RE::NiRTTI*>(RE::NiRTTIAddr::NiStringExtraData))) {
					const auto* strEd = static_cast<const RE::NiStringExtraData*>(ed);
					const char* val = (strEd->m_pString && strEd->m_pString[0] != '\0') ? strEd->m_pString : "<empty>";
					if (a_outHasHdt && ContainsCaseInsensitive(val, "HDT")) {
						*a_outHasHdt = true;
					}
					out += std::format("{}='{}'", edName, val);
				} else {
					out += edName;
				}
			}
			return out.empty() ? "none" : out;
		}

		bool IsTrackedPauseMenu(const RE::BSFixedString& a_menuName) noexcept
		{
			const std::string_view sv = a_menuName.c_str() ? a_menuName.c_str() : "";
			return sv == "InventoryMenu" ||
			       sv == "Console" ||
			       sv == "FavoritesMenu" ||
			       sv == "TweenMenu" ||
			       sv == "ContainerMenu" ||
			       sv == "BarterMenu" ||
			       sv == "MagicMenu" ||
			       sv == "RaceSex Menu";
		}

		std::string FormatHeadSlots(std::uint32_t a_mask)
		{
			std::string result = "[";
			bool        first = true;
			auto appendIf = [&](std::uint32_t a_bit, const char* a_label) {
				if ((a_mask & a_bit) != 0) {
					if (!first) result += ", ";
					result += a_label;
					first = false;
				}
			};
			appendIf(kSlotHead, "kHead(30)");
			appendIf(kSlotHair, "kHair(31)");
			appendIf(kSlotBody, "kBody(32)");
			appendIf(kSlotLongHair, "kLongHair(41)");
			appendIf(kSlotCirclet, "kCirclet(42)");
			if (first) result += "none";
			result += std::format("] (mask=0x{:08X})", a_mask);
			return result;
		}

		std::string_view GetArmorEditorID(const RE::TESObjectARMO* a_armor)
		{
			if (!a_armor) {
				return {};
			}
			if (const char* rawEdid = a_armor->GetFormEditorID(); rawEdid && rawEdid[0] != '\0') {
				return rawEdid;
			}
			if (const char* po3Edid = Po3Tweaks::GetFormEditorID(a_armor->GetFormID()); po3Edid && po3Edid[0] != '\0') {
				return po3Edid;
			}
			return {};
		}

		bool IsWigArmor(const RE::TESObjectARMO* a_armor, RE::TESRace* a_race)
		{
			if (!a_armor) {
				return false;
			}

			const char*            rawName = a_armor->fullName.GetFullName();
			const std::string_view name = rawName ? rawName : "";
			const std::string_view edid = GetArmorEditorID(a_armor);

			if (Settings::MatchesForceHideHair(name, edid) || Settings::MatchesForceShowHair(name, edid)) {
				return false;
			}

			auto matchesWigText = [](std::string_view a_text) {
				if (a_text.empty()) {
					return false;
				}
				if (ContainsCaseInsensitive(a_text, "wig") && !ContainsCaseInsensitive(a_text, "twig")) {
					return true;
				}
				return Settings::MatchesCustomWigToken(a_text);
			};

			for (const auto* kw : a_armor->GetKeywords()) {
				if (kw && !kw->formEditorID.empty() && matchesWigText(kw->formEditorID.c_str())) {
					return true;
				}
			}

			if (matchesWigText(name) || matchesWigText(edid)) {
				return true;
			}

			for (const auto* arma : a_armor->armorAddons) {
				if (!arma || (a_race && !arma->IsValidRace(a_race))) {
					continue;
				}
				const char* mPath = RE::GetARMABipedModelPath(arma, false);
				const char* fPath = RE::GetARMABipedModelPath(arma, true);
				if ((mPath && matchesWigText(mPath)) || (fPath && matchesWigText(fPath))) {
					return true;
				}
			}

			return false;
		}

		struct ArmorHeadClassification
		{
			std::uint32_t                   armoMask{ 0 };
			std::uint32_t                   armaUnionMask{ 0 };
			std::uint32_t                   combinedMask{ 0 };
			std::vector<RE::TESObjectARMA*> matchingAddons;
			bool                            hasAnyHeadSlot{ false };
			bool                            hasHeadSlot{ false };
			bool                            hasBodySlot{ false };
			bool                            hasLongHairSlot{ false };
			bool                            isWig{ false };
			bool                            isForceShow{ false };
			bool                            isPreHood{ false };
			bool                            isExcludedHeadgear{ false };
			bool                            isActiveHeadgear{ false };
			bool                            isCirclet{ false };  // slot 42 only: vanilla leaves hair drawn under it
		};

		ArmorHeadClassification ClassifyArmorHeadSlots(const RE::TESObjectARMO* a_armor, RE::TESRace* a_race)
		{
			ArmorHeadClassification info;
			if (!a_armor) {
				return info;
			}

			info.armoMask = static_cast<std::uint32_t>(a_armor->bipedModel.bipedObjectSlots);
			for (auto* arma : a_armor->armorAddons) {
				if (arma && (!a_race || arma->IsValidRace(a_race))) {
					info.matchingAddons.push_back(arma);
					info.armaUnionMask |= RE::GetARMASlotMask(arma);
				}
			}

			info.combinedMask = info.armoMask | info.armaUnionMask;
			info.hasAnyHeadSlot = (info.combinedMask & kHeadSlotMaskBits) != 0;
			info.hasHeadSlot = (info.combinedMask & kSlotHead) != 0;
			info.hasBodySlot = (info.combinedMask & kSlotBody) != 0;
			info.hasLongHairSlot = (info.combinedMask & kSlotLongHair) != 0;
			info.isWig = IsWigArmor(a_armor, a_race);
			if (info.isWig) {
				return info;
			}

			const bool hasHairOrLongHair = ((info.combinedMask & kSlotHair) != 0) || info.hasLongHairSlot;
			const char*            rawName = a_armor->fullName.GetFullName();
			const std::string_view name = rawName ? rawName : "";
			const std::string_view edid = GetArmorEditorID(a_armor);

			const bool isForceHide = Settings::MatchesForceHideHair(name, edid);
			const bool isForceShow = !isForceHide && Settings::MatchesForceShowHair(name, edid);
			const bool isHiddenBySlotOrForce = info.hasHeadSlot || isForceHide;

			constexpr std::array<std::string_view, 6> kHoodKeywords{
				"hood", "cowl", "robe", "cloak", "shroud", "mantle"
			};
			constexpr std::array<std::string_view, 7> kHelmetOverrideKeywords{
				"helmet", "helm", "hat", "cap", "circlet", "crown", "tiara"
			};

			bool isPreHood = false;
			if (!isHiddenBySlotOrForce && !isForceShow && hasHairOrLongHair) {
				if (info.hasBodySlot) {
					isPreHood = true;
				} else if (!HasAnySubstring(name, kHelmetOverrideKeywords)) {
					if (HasAnySubstring(name, kHoodKeywords) || HasAnySubstring(edid, kHoodKeywords)) {
						isPreHood = true;
					} else {
						for (const auto* arma : info.matchingAddons) {
							if (!arma) continue;
							const char* mPath = RE::GetARMABipedModelPath(arma, false);
							const char* fPath = RE::GetARMABipedModelPath(arma, true);
							if ((mPath && HasAnySubstring(mPath, kHoodKeywords)) ||
							    (fPath && HasAnySubstring(fPath, kHoodKeywords))) {
								isPreHood = true;
								break;
							}
						}
					}
				}
			}

			const std::int32_t hoodMode = Settings::GetHoodHairMode();
			info.isForceShow = isForceShow;
			info.isPreHood = isPreHood;
			info.isExcludedHeadgear = isHiddenBySlotOrForce || (isPreHood && hoodMode == 0);
			info.isActiveHeadgear = !info.isExcludedHeadgear && hasHairOrLongHair;
			info.isCirclet = !isForceHide && !hasHairOrLongHair && !info.hasHeadSlot && !info.hasBodySlot &&
			                 ((info.combinedMask & kSlotCirclet) != 0u);
			return info;
		}

		struct CurrentHeadgearState
		{
			bool                            hasHiddenHairHeadgear{ false };
			RE::TESObjectARMO*              activeHeadgear{ nullptr };
			RE::TESObjectARMO*              circlet{ nullptr };  // set only when iCircletMode is not 0
			bool                            isPreHood{ false };
			bool                            isForceOpen{ false };
			bool                            hasBodySlot{ false };
			std::vector<RE::TESObjectARMO*> wornHeadArmors;
			std::vector<RE::TESObjectARMO*> wornWigArmors;
		};

		// The armor the hair fit is tracked under: the helmet or hood, else a circlet worn on its own.
		RE::TESObjectARMO* FitGearOf(const CurrentHeadgearState& a_state) noexcept
		{
			return a_state.activeHeadgear ? a_state.activeHeadgear : a_state.circlet;
		}

		CurrentHeadgearState FindCurrentHeadgearState(RE::Actor* a_actor)
		{
			CurrentHeadgearState state;
			if (!a_actor) {
				return state;
			}

			auto*                                        race = a_actor->GetRace();
			std::unordered_set<const RE::TESObjectARMO*> seen;
			const bool                                   fitCirclets = Settings::GetCircletMode() != 0;

			constexpr std::array<std::uint32_t, 4> kHeadBipSlots{
				kBipIdxHead, kBipIdxHair, kBipIdxLongHair, kBipIdxCirclet
			};

			for (const auto bipIdx : kHeadBipSlots) {
				auto* worn = RE::ActorGetWornArmorBySlotIndex(a_actor, bipIdx);
				if (!worn || !seen.insert(worn).second) {
					continue;
				}

				const auto cls = ClassifyArmorHeadSlots(worn, race);
				if (cls.isWig) {
					state.wornWigArmors.push_back(worn);
					continue;
				}

				state.wornHeadArmors.push_back(worn);
				if (cls.isExcludedHeadgear) {
					state.hasHiddenHairHeadgear = true;
					if (Settings::IsDebugLogging()) {
						const char*            rawName = worn->fullName.GetFullName();
						const std::string_view edid = GetArmorEditorID(worn);
						logs::info(
							"  [HeadgearHidden] actor=0x{:08X} blocking armor='{}' (0x{:08X}, edid='{}', armoMask=0x{:08X}, armaMask=0x{:08X})",
							a_actor->GetFormID(),
							SafeStr(rawName),
							worn->GetFormID(),
							edid.empty() ? "<none>" : edid,
							cls.armoMask,
							cls.armaUnionMask);
					}
				} else if (cls.isActiveHeadgear && !state.activeHeadgear) {
					state.activeHeadgear = worn;
					state.isPreHood = cls.isPreHood;
					state.isForceOpen = cls.isForceShow;
					state.hasBodySlot = cls.hasBodySlot;
				} else if (cls.isCirclet && fitCirclets && !state.circlet && !HeadgearAppearanceReplaced(a_actor, worn)) {
					// A transmogged circlet shows another model under its identity: leave it vanilla.
					state.circlet = worn;
				}
			}

			if (auto* biped = RE::ActorGetBiped(a_actor, false)) {
				for (std::uint32_t i = 0; i < RE::BipedAnim::kEditorTotal; ++i) {
					auto* item = biped->objects[i].item;
					if (!item || !item->Is(RE::FormType::Armor)) {
						continue;
					}
					auto* armo = static_cast<RE::TESObjectARMO*>(item);
					if (seen.contains(armo)) {
						continue;
					}
					if (IsWigArmor(armo, race)) {
						seen.insert(armo);
						state.wornWigArmors.push_back(armo);
					}
				}
			}

			return state;
		}

		struct HairDiscoveryResult
		{
			std::vector<RE::NiTriBasedGeom*> allGeoms;
			std::uint32_t                    skippedProxies{ 0 };
		};

		std::mutex                     g_hairZeroDiagMutex;
		std::unordered_set<RE::FormID> g_hairZeroDiagLogged;

		std::string ToLowerAscii(std::string_view a_sv)
		{
			std::string out;
			out.reserve(a_sv.size());
			for (unsigned char c : a_sv) {
				out.push_back(static_cast<char>(std::tolower(c)));
			}
			return out;
		}

		bool IsLikelyNonHairFacePartName(std::string_view a_name)
		{
			constexpr std::array<std::string_view, 12> kNonHairTokens{
				"head", "face", "eye", "brow", "mouth", "teeth", "tongue",
				"scar", "beard", "mustache", "lash", "neck"
			};
			return HasAnySubstring(a_name, kNonHairTokens);
		}

		HairDiscoveryResult CollectActorHairGeometries(
			RE::Actor*                             a_actor,
			RE::BSFaceGenNiNode*                   a_faceNode,
			const std::vector<RE::TESObjectARMO*>& a_wornHeadArmors,
			const std::vector<RE::TESObjectARMO*>& a_wornWigArmors)
		{
			HairDiscoveryResult                           result;
			std::unordered_set<const RE::NiTriBasedGeom*> seen;
			std::unordered_set<std::string>               hairPartNames;
			std::unordered_set<std::string>               hairPartNamesLower;
			std::unordered_set<std::string>               nonHairPartNamesLower;
			std::unordered_set<const RE::TESForm*>        wornArmorSet(a_wornHeadArmors.begin(), a_wornHeadArmors.end());

			if (!a_actor) {
				return result;
			}

			auto tryAddGeom = [&](RE::NiTriBasedGeom* a_geom) {
				if (!a_geom || !seen.insert(a_geom).second) {
					return;
				}
				if (HairSolver::IsCollisionProxyGeometry(a_geom)) {
					++result.skippedProxies;
					if (Settings::IsDebugLogging()) {
						logs::info("  [HairDiscovery] Skipping collision proxy '{}'", SafeStr(RE::GetNiName(a_geom)));
					}
					return;
				}
				result.allGeoms.push_back(a_geom);
			};

			auto* curBiped = RE::ActorGetCurrentBiped(a_actor);
			auto* thirdBiped = RE::ActorGetBiped(a_actor, false);

			if (!a_wornWigArmors.empty()) {
				std::unordered_set<const RE::TESForm*> wornWigSet(a_wornWigArmors.begin(), a_wornWigArmors.end());
				auto scanWigBiped = [&](RE::BipedAnim* a_biped) {
					if (!a_biped) return;
					for (std::uint32_t i = 0; i < RE::BipedAnim::kEditorTotal; ++i) {
						const auto& bipObj = a_biped->objects[i];
						if (!bipObj.partClone || !bipObj.item || !wornWigSet.contains(bipObj.item)) {
							continue;
						}
						RE::TraverseScenegraphGeometries(bipObj.partClone.get(), [&](RE::NiTriBasedGeom* a_geom) {
							tryAddGeom(a_geom);
						});
					}
				};
				scanWigBiped(curBiped);
				if (thirdBiped != curBiped) {
					scanWigBiped(thirdBiped);
				}
				if (!result.allGeoms.empty()) {
					return result;
				}
			}

			auto addPartNameSet = [](RE::BGSHeadPart* a_part, std::unordered_set<std::string>& a_raw, std::unordered_set<std::string>& a_lower) {
				auto record = [&](const char* a_s) {
					if (a_s && a_s[0] != '\0') {
						a_raw.emplace(a_s);
						a_lower.emplace(ToLowerAscii(a_s));
					}
				};
				if (!a_part) return;
				record(a_part->partName.c_str());
				record(a_part->GetFormEditorID());
				for (auto* extra : a_part->extraParts) {
					if (!extra) continue;
					record(extra->partName.c_str());
					record(extra->GetFormEditorID());
				}
			};

			std::unordered_set<std::string> nonHairRawUnused;
			auto registerHeadPart = [&](RE::BGSHeadPart* a_part) {
				if (!a_part) return;
				if (a_part->type == RE::BGSHeadPart::kHair) {
					addPartNameSet(a_part, hairPartNames, hairPartNamesLower);
				} else {
					addPartNameSet(a_part, nonHairRawUnused, nonHairPartNamesLower);
				}
			};

			if (auto* npc = a_actor->GetActorBase()) {
				std::uint8_t numHeadParts = 0;
				if (auto** headParts = RE::GetNPCHeadParts(npc, numHeadParts)) {
					for (std::uint8_t i = 0; i < numHeadParts; ++i) {
						registerHeadPart(headParts[i]);
					}
				}
				if (RE::NPCHasOverlays(npc)) {
					auto**              overlays = RE::NPCGetBaseOverlays(npc);
					const std::uint32_t overlayCount = RE::NPCGetNumBaseOverlays(npc);
					if (overlays) {
						for (std::uint32_t i = 0; i < overlayCount; ++i) {
							registerHeadPart(overlays[i]);
						}
					}
				}
			}

			auto matchesHairNameOrAncestor = [&](RE::NiTriBasedGeom* a_geom, RE::NiAVObject* a_stopAt) -> bool {
				for (const RE::NiAVObject* cur = a_geom; cur && cur != a_stopAt; cur = cur->m_parent) {
					if (cur->m_name && cur->m_name[0] != '\0') {
						if (hairPartNamesLower.contains(ToLowerAscii(cur->m_name))) {
							return true;
						}
					}
				}
				return false;
			};

			// Source A: BSFaceGenNiNodeSkinned subtree
			if (a_faceNode) {
				for (const auto& partName : hairPartNames) {
					if (auto* obj = RE::FindNiObjectByName(a_faceNode, partName.c_str())) {
						if (auto* geom = RE::AsTriBasedGeom(obj)) {
							tryAddGeom(geom);
						} else if (auto* node = RE::AsNiNode(obj)) {
							RE::TraverseScenegraphGeometries(node, [&](RE::NiTriBasedGeom* a_geom) {
								tryAddGeom(a_geom);
							});
						}
					}
				}

				RE::TraverseScenegraphGeometries(a_faceNode, [&](RE::NiTriBasedGeom* a_geom) {
					if (!a_geom || seen.contains(a_geom)) return;
					if (HasHairDismemberSlot(a_geom) || matchesHairNameOrAncestor(a_geom, a_faceNode)) {
						tryAddGeom(a_geom);
					}
				});

				// Fallback for modded BGSHeadPart::kHair meshes without BSDismemberSkinInstance
				// or whose NiTriShape name differs from BGSHeadPart::partName.
				if (result.allGeoms.empty()) {
					RE::TraverseScenegraphGeometries(a_faceNode, [&](RE::NiTriBasedGeom* a_geom) {
						if (!a_geom || seen.contains(a_geom)) return;
						const std::string gLower = ToLowerAscii(SafeStr(RE::GetNiName(a_geom)));
						if (nonHairPartNamesLower.contains(gLower)) {
							return;
						}
						bool hasHairToken = ContainsCaseInsensitive(gLower, "hair");
						bool ancestorIsNonHair = false;
						for (const RE::NiAVObject* cur = a_geom->m_parent; cur && cur != a_faceNode; cur = cur->m_parent) {
							if (cur->m_name && cur->m_name[0] != '\0') {
								const std::string pLower = ToLowerAscii(cur->m_name);
								if (nonHairPartNamesLower.contains(pLower)) {
									ancestorIsNonHair = true;
									break;
								}
								if (ContainsCaseInsensitive(pLower, "hair")) {
									hasHairToken = true;
								}
							}
						}
						if (ancestorIsNonHair) {
							return;
						}
						if (hasHairToken || (!hairPartNamesLower.empty() && !IsLikelyNonHairFacePartName(gLower))) {
							tryAddGeom(a_geom);
						}
					});
				}
			}

			// Source B: BipedAnim kHair(1) and kLongHair(11) slots (excluding worn headgear armor)
			auto scanBiped = [&](RE::BipedAnim* a_biped) {
				if (!a_biped) return;
				constexpr std::array<std::uint32_t, 2> kHairBipSlots{ kBipIdxHair, kBipIdxLongHair };
				for (const auto bipIdx : kHairBipSlots) {
					const auto& bipObj = a_biped->objects[bipIdx];
					if (!bipObj.partClone) continue;
					if (bipObj.item && wornArmorSet.contains(bipObj.item)) continue;

					RE::TraverseScenegraphGeometries(bipObj.partClone.get(), [&](RE::NiTriBasedGeom* a_geom) {
						if (!a_geom || seen.contains(a_geom)) return;
						if (HasHairDismemberSlot(a_geom) || !bipObj.item || matchesHairNameOrAncestor(a_geom, nullptr)) {
							tryAddGeom(a_geom);
						}
					});
				}
			};

			scanBiped(curBiped);
			if (thirdBiped != curBiped) {
				scanBiped(thirdBiped);
			}

			// One-time-per-actor diagnostic dump when bDebugLogging=true and hairGeoms==0 with a valid faceNode
			if (result.allGeoms.empty() && a_faceNode && Settings::IsDebugLogging()) {
				bool shouldLog = false;
				{
					std::scoped_lock lock(g_hairZeroDiagMutex);
					shouldLog = g_hairZeroDiagLogged.insert(a_actor->GetFormID()).second;
				}
				if (shouldLog) {
					std::string partsStr;
					for (const auto& pn : hairPartNames) {
						if (!partsStr.empty()) partsStr += ", ";
						partsStr += pn;
					}
					std::string childrenStr;
					if (a_faceNode->m_children.m_data && a_faceNode->m_children.m_arrayBufLen > 0) {
						for (std::uint16_t i = 0; i < a_faceNode->m_children.m_arrayBufLen; ++i) {
							if (auto* child = a_faceNode->m_children.m_data[i]) {
								if (!childrenStr.empty()) childrenStr += ", ";
								const auto* rtti = child->GetRTTI();
								childrenStr += std::format("'{}'[{}]", SafeStr(RE::GetNiName(child)), rtti ? SafeStr(RE::GetRTTIName(rtti)) : "null");
							}
						}
					}
					std::string wigStr;
					for (auto* wig : a_wornWigArmors) {
						if (!wig) continue;
						bool hasClone = false;
						auto checkClone = [&](RE::BipedAnim* a_b) {
							if (!a_b) return;
							for (std::uint32_t i = 0; i < RE::BipedAnim::kEditorTotal; ++i) {
								if (a_b->objects[i].item == wig && a_b->objects[i].partClone) {
									hasClone = true;
									return;
								}
							}
						};
						checkClone(curBiped);
						if (!hasClone && thirdBiped != curBiped) checkClone(thirdBiped);
						if (!wigStr.empty()) wigStr += ", ";
						wigStr += std::format("0x{:08X}(partClone={})", wig->GetFormID(), hasClone);
					}
					logs::info(
						"  [HairZeroDiag] actor=0x{:08X}: hairPartNames=[{}], faceNodeChildren(cap={})=[{}], wigs=[{}]",
						a_actor->GetFormID(),
						partsStr.empty() ? "none" : partsStr,
						a_faceNode->m_children.m_arrayBufLen,
						childrenStr.empty() ? "none" : childrenStr,
						wigStr.empty() ? "none" : wigStr);
				}
			}

			return result;
		}

		bool IsEligibleNPC(RE::Actor* a_actor, RE::PlayerCharacter* a_player, bool a_checkDistance = true)
		{
			if (!Settings::IsEnabled() || !Settings::IsEnableNPCs() || !a_actor || a_actor->IsPlayerRef()) {
				return false;
			}
			if (a_actor->IsDisabled() || a_actor->IsDeleted() || a_actor->IsDead()) {
				return false;
			}
			if (Settings::IsFollowersOnly() && !a_actor->IsPlayerTeammate()) {
				return false;
			}
			if (!RE::ActorGet3D(a_actor, false) || !RE::ActorGetFaceNodeSkinned(a_actor) || !a_actor->GetActorBase()) {
				return false;
			}
			auto* race = a_actor->GetRace();
			if (!race || (race->data.flags & kRaceFlagFaceGenHead) == 0) {
				return false;
			}
			if (a_checkDistance && a_player) {
				const float maxDist = Settings::GetMaxNPCDistance();
				if (RE::SqrLength(a_actor->GetPosition() - a_player->GetPosition()) > maxDist * maxDist) {
					return false;
				}
			}
			return true;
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

		void InspectSmpHairAndStartProbe(
			RE::PlayerCharacter*                    a_player,
			const std::vector<RE::NiTriBasedGeom*>& a_allHairGeoms,
			const std::string&                      a_stateLabel)
		{
			if (!Settings::IsDebugLogging() || !a_player || a_allHairGeoms.empty()) {
				return;
			}

			bool startedProbe = false;
			for (auto* geom : a_allHairGeoms) {
				if (!geom) continue;

				bool        hasHdtExtra = false;
				std::string extraSummary = FormatExtraDataNames(geom, &hasHdtExtra);
				for (auto* p = geom->m_parent; p && !RE::IsFaceGenNode(p); p = p->m_parent) {
					bool              parentHdt = false;
					const std::string pExtra = FormatExtraDataNames(p, &parentHdt);
					if (parentHdt) hasHdtExtra = true;
					if (pExtra != "none") {
						if (extraSummary == "none") extraSummary = std::format("{}[{}]", SafeStr(RE::GetNiName(p)), pExtra);
						else extraSummary += std::format("; {}[{}]", SafeStr(RE::GetNiName(p)), pExtra);
					}
				}

				const auto*         skinInst = geom->m_spSkinInstance;
				const auto*         skinData = skinInst ? skinInst->m_spSkinData : nullptr;
				const std::uint32_t boneCount = (skinData && skinInst && skinInst->m_ppkBones) ? skinData->m_uiBones : 0u;
				const std::uint32_t clampedBones = (std::min)(boneCount, 1024u);

				std::vector<std::string> physicsBones;
				if (clampedBones > 0 && skinInst->m_ppkBones) {
					for (std::uint32_t i = 0; i < clampedBones; ++i) {
						const auto* bone = skinInst->m_ppkBones[i];
						if (!bone) continue;
						const char* bName = SafeStr(RE::GetNiName(bone));
						if (IsPhysicsBoneName(bName)) {
							physicsBones.emplace_back(bName);
						}
					}
				}

				if ((clampedBones > 2 || hasHdtExtra) && !startedProbe && !physicsBones.empty()) {
					const std::string& chosenBone = (physicsBones.size() >= 3) ? physicsBones[2] : physicsBones.back();
					auto*              root3D = RE::ActorGet3D(a_player, false);
					auto*              faceNode = RE::ActorGetFaceNodeSkinned(a_player);
					auto*              boneObj = root3D ? RE::FindNiObjectByName(root3D, chosenBone.c_str()) : nullptr;
					if (!boneObj && faceNode) boneObj = RE::FindNiObjectByName(faceNode, chosenBone.c_str());
					auto* headObj = root3D ? RE::FindNiObjectByName(root3D, "NPC Head [Head]") : nullptr;

					if (boneObj && headObj) {
						const RE::NiPoint3 worldPos = boneObj->m_worldTransform.pos;
						const RE::NiPoint3 relHead = RE::InvertTransform(headObj->m_worldTransform) * worldPos;
						{
							std::scoped_lock lock(g_smpProbeMutex);
							g_smpProbe = {};
							g_smpProbe.stateLabel = a_stateLabel;
							g_smpProbe.shapeName = SafeStr(RE::GetNiName(geom));
							g_smpProbe.boneName = chosenBone;
							g_smpProbe.startTime = std::chrono::steady_clock::now();
							g_smpProbe.startWorldPos = worldPos;
							g_smpProbe.startRelHeadPos = relHead;
							g_smpProbe.prevRelHeadPos = relHead;
							g_smpProbe.anchored = false;
							g_smpProbeActive.store(true, std::memory_order_release);
						}
						startedProbe = true;
					}
				}
			}
		}

		void TickSmpBoneProbeLocked(RE::PlayerCharacter* a_player)
		{
			if (!a_player || !g_smpProbeActive.load(std::memory_order_acquire)) {
				return;
			}
			auto* root3D = RE::ActorGet3D(a_player, false);
			auto* faceNode = RE::ActorGetFaceNodeSkinned(a_player);
			auto* boneObj = root3D ? RE::FindNiObjectByName(root3D, g_smpProbe.boneName.c_str()) : nullptr;
			if (!boneObj && faceNode) boneObj = RE::FindNiObjectByName(faceNode, g_smpProbe.boneName.c_str());
			auto* headObj = root3D ? RE::FindNiObjectByName(root3D, "NPC Head [Head]") : nullptr;
			if (!boneObj || !headObj) {
				g_smpProbeActive.store(false, std::memory_order_release);
				return;
			}

			const RE::NiPoint3 curWorld = boneObj->m_worldTransform.pos;
			const RE::NiPoint3 curRelHead = RE::InvertTransform(headObj->m_worldTransform) * curWorld;
			const auto         now = std::chrono::steady_clock::now();

			if (!g_smpProbe.anchored) {
				g_smpProbe.anchored = true;
				g_smpProbe.startTime = now;
				g_smpProbe.lastSampleTime = now;
				g_smpProbe.startWorldPos = curWorld;
				g_smpProbe.startRelHeadPos = curRelHead;
				g_smpProbe.prevRelHeadPos = curRelHead;
				return;
			}

			if (std::chrono::duration<double, std::milli>(now - g_smpProbe.lastSampleTime).count() < 4.0) {
				return;
			}
			g_smpProbe.lastSampleTime = now;

			const float deltaWorld = RE::Length(curWorld - g_smpProbe.startWorldPos);
			const float deltaRelHead = RE::Length(curRelHead - g_smpProbe.startRelHeadPos);
			const float stepRelHead = RE::Length(curRelHead - g_smpProbe.prevRelHeadPos);

			++g_smpProbe.frames;
			g_smpProbe.maxDeltaWorld = (std::max)(g_smpProbe.maxDeltaWorld, deltaWorld);
			g_smpProbe.maxDeltaRelHead = (std::max)(g_smpProbe.maxDeltaRelHead, deltaRelHead);
			if (stepRelHead > 1e-4f) ++g_smpProbe.movingFrames;
			g_smpProbe.prevRelHeadPos = curRelHead;

			const double elapsedSec = std::chrono::duration<double>(now - g_smpProbe.startTime).count();
			if (elapsedSec >= 1.0 && g_smpProbe.frames >= 10) {
				logs::info(
					"  [SMPProbe:End] state='{}' shape='{}' bone='{}' elapsed={:.2f}s frames={} movingFrames={} maxDeltaRelHead={:.4f} maxDeltaWorld={:.4f}",
					g_smpProbe.stateLabel, g_smpProbe.shapeName, g_smpProbe.boneName,
					elapsedSec, g_smpProbe.frames, g_smpProbe.movingFrames,
					g_smpProbe.maxDeltaRelHead, g_smpProbe.maxDeltaWorld);
				g_smpProbeActive.store(false, std::memory_order_release);
			}
		}

		bool UnhideHairGeometry(
			ActorTrackState*     a_track,
			RE::NiTriBasedGeom*  a_geom,
			RE::BSFaceGenNiNode* a_faceNode,
			RE::NiAVObject*      a_actorRoot,
			bool&                a_outDismember,
			bool&                a_outUnculled)
		{
			a_outDismember = false;
			a_outUnculled = false;

			if (!a_geom) {
				return false;
			}

			if (auto* dismember = RE::AsBSDismemberSkinInstance(a_geom->m_spSkinInstance)) {
				if (dismember->partitions && dismember->numPartitions > 0 && dismember->numPartitions < 256) {
					bool backedUp = false;
					for (std::uint32_t i = 0; i < dismember->numPartitions; ++i) {
						if (!dismember->partitions[i].visible) {
							if (a_track && !backedUp) {
								RecordDismemberBackup(*a_track, a_geom, dismember);
								backedUp = true;
							}
							const std::uint16_t slotID = dismember->partitions[i].slot;
							dismember->UpdateDismemberPartion(slotID, true);
							if (!dismember->partitions[i].visible) {
								dismember->partitions[i].visible = 1;
								dismember->unk40 = true;
							}
							a_outDismember = true;
						}
					}
				}
			}

			if (RE::GetAppCulled(a_geom)) {
				RE::SetAppCulled(a_geom, false);
				if (a_track) {
					RecordUnculledNode(*a_track, a_geom);
				}
				a_outUnculled = true;
			}

			int depth = 0;
			for (auto* p = a_geom->m_parent; p && depth < 4; p = p->m_parent, ++depth) {
				if (p == a_faceNode || p == a_actorRoot || RE::IsFaceGenNode(p)) {
					break;
				}
				if (RE::GetAppCulled(p)) {
					RE::SetAppCulled(p, false);
					if (a_track) {
						RecordUnculledNode(*a_track, p);
					}
					a_outUnculled = true;
				}
			}

			return a_outDismember || a_outUnculled;
		}

		void UnhideActorHairSynchronously(RE::Actor* a_actor, const char* a_source)
		{
			if (!a_actor) {
				return;
			}

			const RE::FormID actorID = a_actor->GetFormID();
			const auto       state = FindCurrentHeadgearState(a_actor);
			if (state.hasHiddenHairHeadgear || !state.activeHeadgear || HeadgearAppearanceReplaced(a_actor, state.activeHeadgear)) {
				std::scoped_lock lock(g_trackerMutex);
				if (auto it = g_actorTrackers.find(actorID); it != g_actorTrackers.end()) {
					it->second.openHeadgearActive = false;
				}
				return;
			}

			const bool preHoodCullMode = state.isPreHood && !state.isForceOpen && (Settings::GetHoodHairMode() == 1);
			auto*      faceNode = RE::ActorGetFaceNodeSkinned(a_actor);
			auto*      actorRoot = RE::ActorGet3D(a_actor, false);
			if (!faceNode || !actorRoot) {
				return;
			}
			const auto discovery = CollectActorHairGeometries(a_actor, faceNode, state.wornHeadArmors, state.wornWigArmors);

			std::uint32_t dismemberCount = 0;
			std::uint32_t unculledCount = 0;
			std::size_t   prunedRecords = 0;
			{
				std::scoped_lock lock(g_trackerMutex);
				auto&            track = g_actorTrackers[actorID];
				prunedRecords = PruneDetachedHairRecords(track, a_actor, discovery.allGeoms);
				for (auto* geom : discovery.allGeoms) {
					if (ShouldKeepCulledAsHoodAccessory(geom, preHoodCullMode)) {
						continue;
					}
					bool dMod = false;
					bool cMod = false;
					if (UnhideHairGeometry(&track, geom, faceNode, actorRoot, dMod, cMod)) {
						if (dMod) ++dismemberCount;
						if (cMod) ++unculledCount;
					}
				}
			}

			if (prunedRecords > 0 && Settings::IsDebugLogging()) {
				logs::info(
					"  [SyncUnhide:{}] Actor 0x{:08X}: released {} record(s) of hair objects no longer in its 3D",
					a_source, actorID, prunedRecords);
			}
			if ((dismemberCount > 0 || unculledCount > 0) && Settings::IsDebugLogging()) {
				logs::info(
					"  [SyncUnhide:{}] Actor 0x{:08X}: Re-enabled dismember={} un-culled={} hair shape(s) synchronously",
					a_source, actorID, dismemberCount, unculledCount);
			}
		}

		std::uint32_t RehidePreviouslyUnhiddenHair(ActorTrackState& a_track)
		{
			if (a_track.unculledNodesByUs.empty() && a_track.dismemberBackups.empty()) {
				return 0;
			}

			std::uint32_t reCulledNodes = 0;
			for (const auto& nodePtr : a_track.unculledNodesByUs) {
				if (nodePtr && !RE::GetAppCulled(nodePtr.get())) {
					RE::SetAppCulled(nodePtr.get(), true);
					++reCulledNodes;
				}
			}

			std::uint32_t reHidPartitions = 0;
			for (const auto& rec : a_track.dismemberBackups) {
				if (!rec.geom) continue;
				auto* dismember = RE::AsBSDismemberSkinInstance(rec.geom->m_spSkinInstance);
				if (!dismember || !dismember->partitions ||
				    dismember->numPartitions == 0 || dismember->numPartitions >= 256) {
					continue;
				}
				const std::size_t count = (std::min)(
					static_cast<std::size_t>(dismember->numPartitions),
					rec.origPartitionVisible.size());
				for (std::size_t i = 0; i < count; ++i) {
					const bool origVis = rec.origPartitionVisible[i];
					if ((dismember->partitions[i].visible != 0) != origVis) {
						dismember->UpdateDismemberPartion(dismember->partitions[i].slot, origVis);
						dismember->partitions[i].visible = origVis ? 1 : 0;
						if (!origVis) ++reHidPartitions;
					}
				}
				dismember->unk40 = rec.origUnk40;
			}

			if (Settings::IsDebugLogging()) {
				logs::info("  [DirectSwapRehide] Re-culled {} node(s) and re-hid {} partition(s)", reCulledNodes, reHidPartitions);
			}
			return reHidPartitions;
		}

		void CleanupActorState(RE::FormID a_actorID, const char* a_reason, bool a_restoreIfAlive)
		{
			if (a_actorID == 0) {
				return;
			}

			ActorTrackState removedTrack;
			bool            hadTrack = false;
			{
				std::scoped_lock lock(g_trackerMutex);
				if (auto it = g_actorTrackers.find(a_actorID); it != g_actorTrackers.end()) {
					removedTrack = std::move(it->second);
					g_actorTrackers.erase(it);
					hadTrack = true;
				}
			}

			bool       needsEngine3DReset = false;
			RE::Actor* resetActor = nullptr;

			if (a_restoreIfAlive) {
				if (auto* actor = RE::TESForm::LookupByID<RE::Actor>(a_actorID)) {
					if (RE::ActorGet3D(actor, false) && !actor->IsDead()) {
						const auto state = FindCurrentHeadgearState(actor);
						HairSolver::RestoreActorHair(a_actorID);
						if (hadTrack) {
							const std::uint32_t reHidPartitions = RehidePreviouslyUnhiddenHair(removedTrack);
							if (!state.activeHeadgear && !state.hasHiddenHairHeadgear) {
								RestoreHoodCulledAccessories(removedTrack);
							}
							if (reHidPartitions > 0 && (state.activeHeadgear || state.hasHiddenHairHeadgear)) {
								needsEngine3DReset = true;
								resetActor = actor;
							}
						}
					}
				}
			}

			removedTrack = {};
			HairSolver::CleanupActor(a_actorID);

			if (needsEngine3DReset && resetActor && RE::ActorGet3D(resetActor, false) && !resetActor->IsDead()) {
				RE::ActorQueueNiNodeUpdate(resetActor, false);
				if (Settings::IsDebugLogging()) {
					logs::info("[CleanupActor:{}] Triggered QueueNiNodeUpdate(false) on 0x{:08X}", a_reason, a_actorID);
				}
			}
		}

		void CleanupAllNPCTrackers(RE::FormID a_playerFormID, bool a_restoreIfAlive)
		{
			std::vector<RE::FormID> npcIDs;
			{
				std::scoped_lock lock(g_trackerMutex);
				for (const auto& [id, _] : g_actorTrackers) {
					if (id != a_playerFormID) {
						npcIDs.push_back(id);
					}
				}
			}
			for (const auto id : npcIDs) {
				CleanupActorState(id, "CleanupAllNPCs", a_restoreIfAlive);
			}
			HairSolver::CleanupAllNPCs(a_playerFormID);
		}

		void ScanNearbyNPCs(RE::PlayerCharacter* a_player)
		{
			if (!a_player || !Settings::IsEnabled() || !Settings::IsEnableNPCs()) {
				return;
			}
			auto* processLists = RE::ProcessLists::GetSingleton();
			if (!processLists) {
				return;
			}

			for (const auto& handle : processLists->highActorHandles) {
				auto  refrPtr = handle.get();
				auto* refr = refrPtr.get();
				if (!refr || !refr->Is(RE::FormType::ActorCharacter)) {
					continue;
				}
				auto* actor = static_cast<RE::Actor*>(refr);
				if (!IsEligibleNPC(actor, a_player, true)) {
					continue;
				}

				const RE::FormID actorID = actor->GetFormID();
				{
					std::scoped_lock lock(g_trackerMutex);
					if (g_actorTrackers.contains(actorID)) {
						continue;
					}
				}

				if (RE::ActorGetWornArmorBySlotIndex(actor, kBipIdxHair) ||
				    RE::ActorGetWornArmorBySlotIndex(actor, kBipIdxLongHair) ||
				    (Settings::GetCircletMode() != 0 && RE::ActorGetWornArmorBySlotIndex(actor, kBipIdxCirclet))) {
					EnqueueNPCUpdate(actorID);
				}
			}
		}

		void DisableAndRestoreOnMainThread()
		{
			g_smpProbeActive.store(false, std::memory_order_release);
			ClearNPCQueue();

			std::vector<RE::FormID> trackedIDs;
			{
				std::scoped_lock lock(g_trackerMutex);
				for (const auto& [id, _] : g_actorTrackers) {
					trackedIDs.push_back(id);
				}
			}

			for (const auto id : trackedIDs) {
				CleanupActorState(id, "DisableMod", true);
			}

			HairSolver::ClearBackupCache();
		}
	}

	HeadgearInspector* HeadgearInspector::GetSingleton()
	{
		static HeadgearInspector singleton;
		return std::addressof(singleton);
	}

	void HeadgearInspector::Register()
	{
		HairSolver::InstallHooks();

		if (auto* holder = RE::ScriptEventSourceHolder::GetSingleton()) {
			holder->AddEventSink<RE::TESEquipEvent>(GetSingleton());
			holder->AddEventSink<RE::TESObjectLoadedEvent>(GetSingleton());
			holder->AddEventSink<RE::TESDeathEvent>(GetSingleton());
			logs::info("Registered TESEquipEvent, TESObjectLoadedEvent, TESDeathEvent sinks on ScriptEventSourceHolder");
		} else {
			logs::error("Failed to obtain ScriptEventSourceHolder singleton");
		}

		if (auto* niNodeSource = SKSE::GetNiNodeUpdateEventSource()) {
			niNodeSource->AddEventSink(GetSingleton());
			logs::info("Registered NiNodeUpdateEvent sink");
		} else {
			logs::warn("SKSE::GetNiNodeUpdateEventSource() returned null");
		}

		if (auto* ui = RE::UI::GetSingleton()) {
			ui->AddEventSink(GetSingleton());
			logs::info("Registered MenuOpenCloseEvent sink on UI");
		} else {
			logs::warn("RE::UI::GetSingleton() returned null");
		}
	}

	void HeadgearInspector::OnPreLoadGame()
	{
		g_smpProbeActive.store(false, std::memory_order_release);
		ClearNPCQueue();
		{
			std::scoped_lock lock(g_trackerMutex);
			g_actorTrackers.clear();
		}
		HairSolver::ClearBackupCache();
	}

	void HeadgearInspector::OnPostLoadGame()
	{
		ClearNPCQueue();
		{
			std::scoped_lock lock(g_trackerMutex);
			g_actorTrackers.clear();
		}
		g_lastNPCMaintenanceTime = {};
		g_lastNPCDiscoveryTime = {};
		HairSolver::ClearBackupCache();
		if (!Settings::IsEnabled()) {
			return;
		}
		SchedulePlayerUpdate("kPostLoadGame", true);
	}

	void HeadgearInspector::OnNewGame()
	{
		ClearNPCQueue();
		{
			std::scoped_lock lock(g_trackerMutex);
			g_actorTrackers.clear();
		}
		g_lastNPCMaintenanceTime = {};
		g_lastNPCDiscoveryTime = {};
		HairSolver::ClearBackupCache();
		if (!Settings::IsEnabled()) {
			return;
		}
		SchedulePlayerUpdate("kNewGame", true);
	}

	void HeadgearInspector::SetModEnabled(bool a_enabled)
	{
		const bool prev = Settings::IsEnabled();
		Settings::SetEnabled(a_enabled);
		if (prev != a_enabled || Settings::IsDebugLogging()) {
			logs::info("[Settings] Runtime bEnabled set to {}", a_enabled);
		}

		if (auto* taskInterface = SKSE::GetTaskInterface()) {
			taskInterface->AddTask([a_enabled]() {
				if (!a_enabled) {
					DisableAndRestoreOnMainThread();
				} else if (auto* player = RE::PlayerCharacter::GetSingleton()) {
					UpdateActorHeadgear(player, "SetModEnabled:true", false);
					if (Settings::IsEnableNPCs()) {
						ScanNearbyNPCs(player);
					}
				}
			});
		}
	}

	void HeadgearInspector::SetEnableNPCs(bool a_enabled)
	{
		const bool prev = Settings::IsEnableNPCs();
		Settings::SetEnableNPCs(a_enabled);
		if (prev != a_enabled || Settings::IsDebugLogging()) {
			logs::info("[Settings] Runtime bEnableNPCs set to {}", a_enabled);
		}

		if (auto* taskInterface = SKSE::GetTaskInterface()) {
			taskInterface->AddTask([a_enabled]() {
				auto*            player = RE::PlayerCharacter::GetSingleton();
				const RE::FormID playerID = player ? player->GetFormID() : 0x14u;
				if (!a_enabled) {
					ClearNPCQueue();
					CleanupAllNPCTrackers(playerID, true);
				} else if (Settings::IsEnabled() && player) {
					g_lastNPCDiscoveryTime = {};
					ScanNearbyNPCs(player);
				}
			});
		}
	}

	void HeadgearInspector::SetFollowersOnly(bool a_followersOnly)
	{
		const bool prev = Settings::IsFollowersOnly();
		Settings::SetFollowersOnly(a_followersOnly);
		if (prev != a_followersOnly || Settings::IsDebugLogging()) {
			logs::info("[Settings] Runtime bFollowersOnly set to {}", a_followersOnly);
		}

		if (auto* taskInterface = SKSE::GetTaskInterface()) {
			taskInterface->AddTask([a_followersOnly]() {
				auto*            player = RE::PlayerCharacter::GetSingleton();
				const RE::FormID playerID = player ? player->GetFormID() : 0x14u;
				if (a_followersOnly) {
					ClearNPCQueue();
					std::vector<RE::FormID> toRemove;
					{
						std::scoped_lock lock(g_trackerMutex);
						for (const auto& [id, _] : g_actorTrackers) {
							if (id == playerID) continue;
							auto* actor = RE::TESForm::LookupByID<RE::Actor>(id);
							if (!actor || !actor->IsPlayerTeammate()) {
								toRemove.push_back(id);
							}
						}
					}
					for (const auto id : toRemove) {
						CleanupActorState(id, "FollowersOnly:true", true);
					}
				} else if (Settings::IsEnabled() && Settings::IsEnableNPCs() && player) {
					g_lastNPCDiscoveryTime = {};
					ScanNearbyNPCs(player);
				}
			});
		}
	}

	void HeadgearInspector::RefreshAllActiveActors()
	{
		if (auto* taskInterface = SKSE::GetTaskInterface()) {
			taskInterface->AddTask([]() {
				if (!Settings::IsEnabled()) return;
				auto* player = RE::PlayerCharacter::GetSingleton();
				if (player) {
					UpdateActorHeadgear(player, "SMF:Refresh", false);
				}
				if (Settings::IsEnableNPCs() && player) {
					std::vector<RE::FormID> npcIDs;
					const RE::FormID        playerID = player->GetFormID();
					{
						std::scoped_lock lock(g_trackerMutex);
						for (const auto& [id, _] : g_actorTrackers) {
							if (id != playerID) npcIDs.push_back(id);
						}
					}
					for (const auto id : npcIDs) {
						EnqueueNPCUpdate(id);
					}
					g_lastNPCDiscoveryTime = {};
					ScanNearbyNPCs(player);
				}
			});
		}
	}

	void HeadgearInspector::OnPlayerItemEquippedSync(RE::PlayerCharacter* a_player)
	{
		if (!Settings::IsEnabled()) return;
		UnhideActorHairSynchronously(a_player, "OnItemEquipped");
	}

	void HeadgearInspector::OnNPC3DAttached(RE::Character* a_npc)
	{
		if (a_npc && !a_npc->IsPlayerRef() && Settings::IsEnabled() && Settings::IsEnableNPCs()) {
			EnqueueNPCUpdate(a_npc->GetFormID());
		}
	}

	bool HeadgearInspector::HandlesActor(RE::Actor* a_actor)
	{
		if (!a_actor || !Settings::IsEnabled()) {
			return false;
		}
		return a_actor->IsPlayerRef() || IsEligibleNPC(a_actor, nullptr, false);
	}

	void HeadgearInspector::OnNPCItemEquipped(RE::Character* a_npc)
	{
		if (a_npc && !a_npc->IsPlayerRef() && Settings::IsEnabled() && Settings::IsEnableNPCs()) {
			EnqueueNPCUpdate(a_npc->GetFormID());
		}
	}

	void HeadgearInspector::OnActor3DDetaching(RE::FormID a_actorID)
	{
		if (a_actorID == 0) return;

		bool tracked = false;
		{
			std::scoped_lock lock(g_trackerMutex);
			tracked = g_actorTrackers.contains(a_actorID);
		}
		if (!tracked) {
			return;
		}

		const auto cleanup = [](RE::FormID a_id) {
			CleanupActorState(a_id, "Character::Set3D(null)", false);
		};

		if (!HairSolver::IsOnMainThread()) {
			if (auto* taskInterface = SKSE::GetTaskInterface()) {
				if (Settings::IsDebugLogging()) {
					logs::info("[HeadgearInspector] Deferring Character::Set3D(null) cleanup for tracked actor 0x{:08X} to main thread", a_actorID);
				}
				taskInterface->AddTask([a_actorID, cleanup]() {
					cleanup(a_actorID);
					auto* actor = RE::TESForm::LookupByID<RE::Actor>(a_actorID);
					if (actor && RE::ActorGet3D(actor, false) && Settings::IsEnabled() && Settings::IsEnableNPCs()) {
						EnqueueNPCUpdate(a_actorID);
					}
				});
				return;
			}
		}

		cleanup(a_actorID);
	}

	bool HeadgearInspector::IsSmpProbeActive() noexcept
	{
		return g_smpProbeActive.load(std::memory_order_acquire);
	}

	void HeadgearInspector::OnFaceGenOnVisibleForProbe(RE::BSFaceGenNiNode* a_faceNode)
	{
		if (!a_faceNode || !g_smpProbeActive.load(std::memory_order_acquire)) {
			return;
		}
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!player || a_faceNode != RE::ActorGetFaceNodeSkinned(player)) {
			return;
		}
		if (auto* ui = RE::UI::GetSingleton(); ui && ui->GameIsPaused()) {
			return;
		}
		std::scoped_lock lock(g_smpProbeMutex);
		if (!g_smpProbeActive.load(std::memory_order_acquire)) {
			return;
		}
		TickSmpBoneProbeLocked(player);
	}

	void HeadgearInspector::OnPlayerUpdateTick(RE::PlayerCharacter* a_player)
	{
		if (!a_player || !Settings::IsEnabled()) {
			return;
		}

		const auto       now = std::chrono::steady_clock::now();
		const RE::FormID playerID = a_player->GetFormID();

		// 1. Player visibility persistence, helmet retry, hair-attach poll & biped 3D fingerprint monitor
		{
			std::vector<RE::NiRefPtr<RE::NiTriBasedGeom>> trackedGeomsCopy;
			bool                                          playerRetryDue = false;
			RE::FormID                                    retryGearID = 0;
			bool                                          hairWaitDue = false;
			RE::FormID                                    hairWaitGearID = 0;

			{
				std::scoped_lock lock(g_trackerMutex);
				if (auto it = g_actorTrackers.find(playerID); it != g_actorTrackers.end()) {
					auto& track = it->second;
					if (track.openHeadgearActive && !track.trackedHairGeoms.empty()) {
						trackedGeomsCopy = track.trackedHairGeoms;
					}
					if (track.retryActive) {
						if (std::chrono::duration<double, std::milli>(now - track.lastRetryTime).count() >= kRetryIntervalMs) {
							playerRetryDue = true;
							retryGearID = track.retryHeadgearFormID;
						}
					} else if (track.hairWaitActive) {
						if (std::chrono::duration<double, std::milli>(now - track.hairWaitLastPollTime).count() >= kHairAttachPollIntervalMs) {
							hairWaitGearID = track.hairWaitHeadgearFormID;
							if (track.hairWaitPolls >= kMaxHairAttachPolls) {
								CancelHairAttachWait(track);
							} else {
								++track.hairWaitPolls;
								track.hairWaitLastPollTime = now;
								hairWaitDue = true;
							}
						}
					}
				}
			}

			if (!trackedGeomsCopy.empty()) {
				auto* faceNode = RE::ActorGetFaceNodeSkinned(a_player);
				auto* actorRoot = RE::ActorGet3D(a_player, false);
				if (faceNode) {
					HairSolver::ReapplyIfOverwritten("Player:Tick", faceNode, false);
				}
				std::scoped_lock lock(g_trackerMutex);
				if (auto it = g_actorTrackers.find(playerID); it != g_actorTrackers.end()) {
					for (const auto& geomPtr : trackedGeomsCopy) {
						if (!geomPtr) continue;
						bool dMod = false, cMod = false;
						UnhideHairGeometry(&it->second, geomPtr.get(), faceNode, actorRoot, dMod, cMod);
					}
				}
			}

			if (playerRetryDue) {
				const auto state = FindCurrentHeadgearState(a_player);
				if (state.hasHiddenHairHeadgear || !FitGearOf(state) ||
				    FitGearOf(state)->GetFormID() != retryGearID) {
					std::scoped_lock lock(g_trackerMutex);
					if (auto it = g_actorTrackers.find(playerID); it != g_actorTrackers.end()) {
						CancelHelmetRetry(it->second);
					}
				} else {
					{
						std::scoped_lock lock(g_trackerMutex);
						if (auto it = g_actorTrackers.find(playerID); it != g_actorTrackers.end()) {
							++it->second.retryAttempts;
							it->second.lastRetryTime = now;
						}
					}
					UpdateActorHeadgear(a_player, "Retry:Helmet3D", true);
				}
			}

			if (hairWaitDue) {
				const auto state = FindCurrentHeadgearState(a_player);
				if (state.hasHiddenHairHeadgear || !FitGearOf(state) ||
				    FitGearOf(state)->GetFormID() != hairWaitGearID) {
					std::scoped_lock lock(g_trackerMutex);
					if (auto it = g_actorTrackers.find(playerID); it != g_actorTrackers.end()) {
						CancelHairAttachWait(it->second);
					}
				} else {
					UpdateActorHeadgear(a_player, "Retry:HairAttach", true);
				}
			}

			{
				RE::FormID            activeGearID = 0;
				RE::FormID            activeCircletID = 0;
				Headgear3DFingerprint savedFp;
				bool                  retryActive = false;
				{
					std::scoped_lock lock(g_trackerMutex);
					if (auto it = g_actorTrackers.find(playerID); it != g_actorTrackers.end()) {
						activeGearID = it->second.activeHeadgearFormID;
						activeCircletID = it->second.activeCircletFormID;
						savedFp = it->second.activeHeadgear3DFingerprint;
						retryActive = it->second.retryActive;
					}
				}
				if (activeGearID != 0 && !retryActive) {
					if (auto* gear = RE::TESForm::LookupByID<RE::TESObjectARMO>(activeGearID)) {
						const auto curFp = ComputeTrackedFitFingerprint(a_player, gear, activeCircletID);
						if (!curFp.SameObjects(savedFp)) {
							LogHeadgear3DChange(playerID, savedFp, curFp);
							UpdateActorHeadgear(a_player, "Biped3DChanged", false);
						} else if (!curFp.SameMesh(savedFp) &&
						           std::chrono::duration<double, std::milli>(now - g_lastPlayerMeshRefitTime).count() >= kMinMeshRefitIntervalMs) {
							g_lastPlayerMeshRefitTime = now;
							LogHeadgear3DChange(playerID, savedFp, curFp);
							UpdateActorHeadgear(a_player, "Biped3DChanged:Mesh", false);
						} else if (curFp.SameMesh(savedFp) && HairSolver::IsHairChangedByOtherMod(playerID) && TakePlayerHairRefitTurn(now)) {
							UpdateActorHeadgear(a_player, "HairChangedByOtherMod", false);
						}
					}
				}
			}
		}

		if (!Settings::IsEnableNPCs()) {
			return;
		}

		// 2. Frame-budgeted NPC pending queue drain
		for (std::size_t processed = 0; processed < kMaxNPCsPerFrame; ++processed) {
			const double frameElapsedMs = std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - now).count();
			if (processed > 0 && frameElapsedMs >= kMaxNPCFrameBudgetMs) {
				break;
			}

			RE::FormID nextNPC = 0;
			{
				std::scoped_lock lock(g_npcQueueMutex);
				if (g_npcPendingQueue.empty()) break;
				nextNPC = g_npcPendingQueue.front();
				g_npcPendingQueue.pop_front();
				g_npcPendingSet.erase(nextNPC);
			}

			auto* actor = RE::TESForm::LookupByID<RE::Actor>(nextNPC);
			if (IsEligibleNPC(actor, a_player, true)) {
				UpdateActorHeadgear(actor, "NPCQueue", false);
			} else {
				const bool aliveWith3D = actor && RE::ActorGet3D(actor, false) && !actor->IsDead();
				CleanupActorState(nextNPC, "NPCQueue:Ineligible", aliveWith3D);
			}
		}

		// 3. Periodic tracked-NPC maintenance (500 ms)
		if (g_lastNPCMaintenanceTime.time_since_epoch().count() == 0 ||
		    std::chrono::duration<double, std::milli>(now - g_lastNPCMaintenanceTime).count() >= kNPCMaintenanceIntervalMs) {
			g_lastNPCMaintenanceTime = now;

			std::vector<RE::FormID> trackedNPCs;
			{
				std::scoped_lock lock(g_trackerMutex);
				for (const auto& [id, _] : g_actorTrackers) {
					if (id != playerID) trackedNPCs.push_back(id);
				}
			}

			const float hysteresisDist = Settings::GetMaxNPCDistance() * 1.15f;
			const float hysteresisDistSq = hysteresisDist * hysteresisDist;

			for (const auto npcID : trackedNPCs) {
				auto* actor = RE::TESForm::LookupByID<RE::Actor>(npcID);
				if (!IsEligibleNPC(actor, a_player, false) ||
				    RE::SqrLength(actor->GetPosition() - a_player->GetPosition()) > hysteresisDistSq) {
					const bool aliveWith3D = actor && RE::ActorGet3D(actor, false) && !actor->IsDead();
					CleanupActorState(npcID, "NPCMaintenance:OutOfRangeOrInvalid", aliveWith3D);
					continue;
				}

				auto* faceNode = RE::ActorGetFaceNodeSkinned(actor);
				auto* actorRoot = RE::ActorGet3D(actor, false);

				bool                  retryDue = false;
				bool                  retryActive = false;
				RE::FormID            activeGearID = 0;
				RE::FormID            activeCircletID = 0;
				Headgear3DFingerprint savedFp;
				{
					std::scoped_lock lock(g_trackerMutex);
					if (auto it = g_actorTrackers.find(npcID); it != g_actorTrackers.end()) {
						auto& track = it->second;
						if (track.openHeadgearActive && !track.trackedHairGeoms.empty()) {
							for (const auto& geomPtr : track.trackedHairGeoms) {
								if (!geomPtr) continue;
								bool dMod = false, cMod = false;
								UnhideHairGeometry(&track, geomPtr.get(), faceNode, actorRoot, dMod, cMod);
							}
						}
						if (track.retryActive &&
						    std::chrono::duration<double, std::milli>(now - track.lastRetryTime).count() >= kRetryIntervalMs) {
							++track.retryAttempts;
							track.lastRetryTime = now;
							retryDue = true;
						}
						retryActive = track.retryActive;
						activeGearID = track.activeHeadgearFormID;
						activeCircletID = track.activeCircletFormID;
						savedFp = track.activeHeadgear3DFingerprint;
					}
				}

				if (faceNode) {
					HairSolver::ReapplyIfOverwritten("NPC:Tick", faceNode, true);
				}

				if (retryDue) {
					UpdateActorHeadgear(actor, "NPC:RetryHelmet3D", true);
				} else if (!retryActive && activeGearID != 0) {
					if (auto* gear = RE::TESForm::LookupByID<RE::TESObjectARMO>(activeGearID)) {
						const auto curFp = ComputeTrackedFitFingerprint(actor, gear, activeCircletID);
						const bool sameObjects = curFp.SameObjects(savedFp);
						if (!sameObjects || !curFp.SameMesh(savedFp)) {
							LogHeadgear3DChange(npcID, savedFp, curFp);
							UpdateActorHeadgear(actor, sameObjects ? "NPC:Biped3DChanged:Mesh" : "NPC:Biped3DChanged", false);
						} else if (HairSolver::IsHairChangedByOtherMod(npcID)) {
							UpdateActorHeadgear(actor, "NPC:HairChangedByOtherMod", false);
						}
					}
				}
			}
		}

		// 4. Periodic nearby NPC discovery sweep (1500 ms)
		if (g_lastNPCDiscoveryTime.time_since_epoch().count() == 0 ||
		    std::chrono::duration<double, std::milli>(now - g_lastNPCDiscoveryTime).count() >= kNPCDiscoveryIntervalMs) {
			g_lastNPCDiscoveryTime = now;
			ScanNearbyNPCs(a_player);
		}
	}

	void HeadgearInspector::SchedulePlayerUpdate(const char* a_reason, bool a_clearCache)
	{
		if (a_clearCache) {
			g_clearCachePending.store(true, std::memory_order_release);
		}
		if (g_updatePending.exchange(true, std::memory_order_acq_rel)) {
			return;
		}
		if (auto* taskInterface = SKSE::GetTaskInterface()) {
			taskInterface->AddTask([a_reason]() {
				g_updatePending.store(false, std::memory_order_release);
				if (g_clearCachePending.exchange(false, std::memory_order_acq_rel)) {
					HairSolver::ClearBackupCache();
				}
				if (auto* player = RE::PlayerCharacter::GetSingleton()) {
					UpdateActorHeadgear(player, a_reason, false);
				}
			});
		} else {
			g_updatePending.store(false, std::memory_order_release);
		}
	}

	RE::BSEventNotifyControl HeadgearInspector::ProcessEvent(
		const RE::TESEquipEvent* a_event,
		RE::BSTEventSource<RE::TESEquipEvent>*)
	{
		if (!Settings::IsEnabled() || !a_event || !a_event->actor) {
			return RE::BSEventNotifyControl::kContinue;
		}
		auto* refr = a_event->actor.get();
		if (!refr || !refr->Is(RE::FormType::ActorCharacter)) {
			return RE::BSEventNotifyControl::kContinue;
		}
		auto* actor = static_cast<RE::Actor*>(refr);

		if (!actor->IsPlayerRef()) {
			if (!Settings::IsEnableNPCs() || actor->IsDead()) {
				return RE::BSEventNotifyControl::kContinue;
			}
			const RE::FormID actorID = actor->GetFormID();
			bool             alreadyTracked = false;
			{
				std::scoped_lock lock(g_trackerMutex);
				alreadyTracked = g_actorTrackers.contains(actorID);
			}
			if (alreadyTracked) {
				EnqueueNPCUpdate(actorID);
				return RE::BSEventNotifyControl::kContinue;
			}
			if (auto* armor = RE::TESForm::LookupByID<RE::TESObjectARMO>(a_event->baseObject)) {
				const auto cls = ClassifyArmorHeadSlots(armor, actor->GetRace());
				if (cls.hasAnyHeadSlot || cls.isWig) {
					EnqueueNPCUpdate(actorID);
				}
			}
			return RE::BSEventNotifyControl::kContinue;
		}

		auto* armor = RE::TESForm::LookupByID<RE::TESObjectARMO>(a_event->baseObject);
		if (!armor) {
			if (auto* taskInterface = SKSE::GetTaskInterface()) {
				taskInterface->AddTask([]() {
					if (auto* player = RE::PlayerCharacter::GetSingleton()) {
						CheckHairPartitionsOnly(player, "TESEquipEvent(non-armor)");
					}
				});
			}
			return RE::BSEventNotifyControl::kContinue;
		}

		auto*      player = RE::PlayerCharacter::GetSingleton();
		auto*      race = player ? player->GetRace() : nullptr;
		const auto cls = ClassifyArmorHeadSlots(armor, race);

		if (!cls.hasAnyHeadSlot && !cls.isWig) {
			if (auto* taskInterface = SKSE::GetTaskInterface()) {
				taskInterface->AddTask([]() {
					if (auto* player = RE::PlayerCharacter::GetSingleton()) {
						CheckHairPartitionsOnly(player, "TESEquipEvent(non-head)");
					}
				});
			}
			return RE::BSEventNotifyControl::kContinue;
		}

		if (Settings::IsDebugLogging()) {
			logs::info(
				"[TESEquipEvent] {} '{}' (0x{:08X}, edid='{}') | active={} preHood={} excluded={} wig={} circlet={} | ARMO={} | ARMA={}",
				a_event->equipped ? "EQUIPPED" : "UNEQUIPPED",
				SafeStr(armor->fullName.GetFullName()),
				armor->GetFormID(),
				GetArmorEditorID(armor),
				cls.isActiveHeadgear, cls.isPreHood, cls.isExcludedHeadgear, cls.isWig, cls.isCirclet,
				FormatHeadSlots(cls.armoMask), FormatHeadSlots(cls.armaUnionMask));
		}

		if (a_event->equipped && cls.isActiveHeadgear && player) {
			UnhideActorHairSynchronously(player, "TESEquipEvent");
		}

		SchedulePlayerUpdate("TESEquipEvent", false);
		return RE::BSEventNotifyControl::kContinue;
	}

	RE::BSEventNotifyControl HeadgearInspector::ProcessEvent(
		const SKSE::NiNodeUpdateEvent* a_event,
		RE::BSTEventSource<SKSE::NiNodeUpdateEvent>*)
	{
		if (!Settings::IsEnabled() || !a_event || !a_event->reference) {
			return RE::BSEventNotifyControl::kContinue;
		}
		if (a_event->reference->IsPlayerRef()) {
			SchedulePlayerUpdate("NiNodeUpdateEvent", false);
		} else if (Settings::IsEnableNPCs() && a_event->reference->Is(RE::FormType::ActorCharacter)) {
			auto* actor = static_cast<RE::Actor*>(a_event->reference);
			if (!actor->IsDead()) {
				EnqueueNPCUpdate(actor->GetFormID());
			}
		}
		return RE::BSEventNotifyControl::kContinue;
	}

	RE::BSEventNotifyControl HeadgearInspector::ProcessEvent(
		const RE::MenuOpenCloseEvent* a_event,
		RE::BSTEventSource<RE::MenuOpenCloseEvent>*)
	{
		if (!a_event || !Settings::IsEnabled() || !IsTrackedPauseMenu(a_event->menuName)) {
			return RE::BSEventNotifyControl::kContinue;
		}

		if (!a_event->opening && std::string_view(a_event->menuName.c_str()) == RE::RaceSexMenu::MENU_NAME) {
			SchedulePlayerUpdate("RaceSexMenu:Close", true);
			return RE::BSEventNotifyControl::kContinue;
		}

		if (HairSolver::HasActiveDeformation()) {
			if (auto* player = RE::PlayerCharacter::GetSingleton()) {
				HairSolver::ReapplyIfOverwritten(
					a_event->opening ? "Menu:Open" : "Menu:Close",
					RE::ActorGetFaceNodeSkinned(player),
					false);
			}
			if (auto* taskInterface = SKSE::GetTaskInterface()) {
				const bool opening = a_event->opening;
				taskInterface->AddTask([opening]() {
					if (auto* player = RE::PlayerCharacter::GetSingleton()) {
						HairSolver::ReapplyIfOverwritten(
							opening ? "Menu:OpenDeferred" : "Menu:CloseDeferred",
							RE::ActorGetFaceNodeSkinned(player),
							true);
					}
				});
			}
		}
		return RE::BSEventNotifyControl::kContinue;
	}

	RE::BSEventNotifyControl HeadgearInspector::ProcessEvent(
		const RE::TESObjectLoadedEvent* a_event,
		RE::BSTEventSource<RE::TESObjectLoadedEvent>*)
	{
		if (!a_event || a_event->formID == 0 || a_event->formID == 0x14u) {
			return RE::BSEventNotifyControl::kContinue;
		}

		const RE::FormID formID = a_event->formID;
		if (!a_event->loaded) {
			bool isTracked = false;
			{
				std::scoped_lock lock(g_trackerMutex);
				isTracked = g_actorTrackers.contains(formID);
			}
			if (isTracked) {
				if (auto* taskInterface = SKSE::GetTaskInterface()) {
					taskInterface->AddTask([formID]() {
						CleanupActorState(formID, "TESObjectLoaded:Unload", false);
					});
				}
			}
			return RE::BSEventNotifyControl::kContinue;
		}

		if (Settings::IsEnabled() && Settings::IsEnableNPCs()) {
			if (auto* actor = RE::TESForm::LookupByID<RE::Actor>(formID);
			    actor && !actor->IsPlayerRef() && !actor->IsDead()) {
				EnqueueNPCUpdate(formID);
			}
		}
		return RE::BSEventNotifyControl::kContinue;
	}

	RE::BSEventNotifyControl HeadgearInspector::ProcessEvent(
		const RE::TESDeathEvent* a_event,
		RE::BSTEventSource<RE::TESDeathEvent>*)
	{
		if (!a_event || !a_event->actorDying || a_event->actorDying->IsPlayerRef()) {
			return RE::BSEventNotifyControl::kContinue;
		}
		const RE::FormID actorID = a_event->actorDying->GetFormID();
		if (actorID != 0) {
			if (auto* taskInterface = SKSE::GetTaskInterface()) {
				taskInterface->AddTask([actorID]() {
					CleanupActorState(actorID, "TESDeathEvent", false);
				});
			}
		}
		return RE::BSEventNotifyControl::kContinue;
	}

	void HeadgearInspector::CheckHairPartitionsOnly(RE::Actor* a_actor, const char* a_reason)
	{
		if (!Settings::IsEnabled() || !a_actor) return;
		const auto state = FindCurrentHeadgearState(a_actor);
		if (state.hasHiddenHairHeadgear || !state.activeHeadgear || HeadgearAppearanceReplaced(a_actor, state.activeHeadgear)) {
			return;
		}
		const bool preHoodCullMode = state.isPreHood && !state.isForceOpen && (Settings::GetHoodHairMode() == 1);
		auto*      faceNode = RE::ActorGetFaceNodeSkinned(a_actor);
		if (!faceNode) return;

		auto*      actorRoot = RE::ActorGet3D(a_actor, false);
		const auto discovery = CollectActorHairGeometries(a_actor, faceNode, state.wornHeadArmors, state.wornWigArmors);
		bool       anyReset = false;
		{
			std::scoped_lock lock(g_trackerMutex);
			auto&            track = g_actorTrackers[a_actor->GetFormID()];
			PruneDetachedHairRecords(track, a_actor, discovery.allGeoms);
			for (auto* geom : discovery.allGeoms) {
				if (ShouldKeepCulledAsHoodAccessory(geom, preHoodCullMode)) continue;
				bool dMod = false, cMod = false;
				if (UnhideHairGeometry(&track, geom, faceNode, actorRoot, dMod, cMod)) {
					anyReset = true;
				}
			}
		}
		if (anyReset) {
			logs::warn("[PersistenceCheck:{}] Skyrim reset hair visibility under '{}' — re-enabled",
				a_reason, SafeStr(state.activeHeadgear->fullName.GetFullName()));
		}
	}

	void HeadgearInspector::UpdateActorHeadgear(RE::Actor* a_actor, const char* a_reason, bool a_fromRetry)
	{
		if (!Settings::IsEnabled()) {
			DisableAndRestoreOnMainThread();
			return;
		}
		if (!a_actor) return;

		const RE::FormID actorID = a_actor->GetFormID();
		const bool       isPlayer = a_actor->IsPlayerRef();
		auto*            faceNode = RE::ActorGetFaceNodeSkinned(a_actor);
		auto*            actorRoot = RE::ActorGet3D(a_actor, false);
		if (!faceNode || !actorRoot) {
			if (!isPlayer) CleanupActorState(actorID, "UpdateActorHeadgear:No3D", false);
			return;
		}

		const auto state = FindCurrentHeadgearState(a_actor);
		const auto discovery = CollectActorHairGeometries(a_actor, faceNode, state.wornHeadArmors, state.wornWigArmors);

		// Transmog / appearance-replacement guard
		if (HeadgearAppearanceReplaced(a_actor, state.activeHeadgear)) {
			HairSolver::RestoreActorHair(actorID);
			const auto fp = ComputeHeadgear3DFingerprint(a_actor, state.activeHeadgear);
			bool       changed = false;
			{
				std::scoped_lock lock(g_trackerMutex);
				auto&            track = g_actorTrackers[actorID];
				changed = track.activeHeadgearFormID != state.activeHeadgear->GetFormID() ||
				          !track.activeHeadgear3DFingerprint.SameObjects(fp) || !track.headgearHiddenByExternalMod;
				RestoreHoodCulledAccessories(track);
				ClearUnhiddenRecords(track);
				ClearTrackedHairGeoms(track);
				CancelHelmetRetry(track);
				CancelHairAttachWait(track);
				track.activeHeadgearFormID = state.activeHeadgear->GetFormID();
				track.activeCircletFormID = 0;
				track.activeHeadgear3DFingerprint = fp;
				track.headgearHiddenByExternalMod = true;
			}
			if (changed) {
				logs::info("[TransmogGuard] actor=0x{:08X} gear=0x{:08X} '{}' displayed addon replaced; suspended fitting until model changes",
					actorID, state.activeHeadgear->GetFormID(), SafeStr(state.activeHeadgear->fullName.GetFullName()));
			}
			return;
		}

		// A circlet worn alone (iCircletMode 1/2) is fitted too; vanilla leaves the hair drawn under it.
		auto* const fitGear = FitGearOf(state);
		const bool  shouldShowAndFitHair = (!state.hasHiddenHairHeadgear && fitGear != nullptr);

		if (Settings::IsDebugLogging() && !a_fromRetry) {
			logs::info(
				"[UpdateActorHeadgear:{}] actor=0x{:08X} player={} hidden={} headgear='{}' (0x{:08X}) circlet='{}' (0x{:08X}, iCircletMode={}) preHood={} forceOpen={} bodySlot={} hairGeoms={} (skippedProxies={}) active={}",
				a_reason, actorID, isPlayer, state.hasHiddenHairHeadgear,
				state.activeHeadgear ? SafeStr(state.activeHeadgear->fullName.GetFullName()) : "<none>",
				state.activeHeadgear ? state.activeHeadgear->GetFormID() : 0u,
				state.circlet ? SafeStr(state.circlet->fullName.GetFullName()) : "<none>",
				state.circlet ? state.circlet->GetFormID() : 0u,
				Settings::GetCircletMode(),
				state.isPreHood, state.isForceOpen, state.hasBodySlot,
				discovery.allGeoms.size(), discovery.skippedProxies, shouldShowAndFitHair);
		}

		if (!shouldShowAndFitHair) {
			HairSolver::RestoreActorHair(actorID);

			std::uint32_t reHidPartitions = 0;
			{
				std::scoped_lock lock(g_trackerMutex);
				if (auto it = g_actorTrackers.find(actorID); it != g_actorTrackers.end()) {
					auto& track = it->second;
					CancelHelmetRetry(track);
					CancelHairAttachWait(track);
					ClearTrackedHairGeoms(track);
					track.activeHeadgearFormID = 0;
					track.activeCircletFormID = 0;
					track.activeHeadgear3DFingerprint = {};
					track.headgearHiddenByExternalMod = false;

					if (state.hasHiddenHairHeadgear) {
						reHidPartitions = RehidePreviouslyUnhiddenHair(track);
						ClearHoodCulledAccessories(track);
					} else {
						RestoreHoodCulledAccessories(track);
					}

					ClearUnhiddenRecords(track);
					if (!isPlayer) g_actorTrackers.erase(it);
				}
			}

			if (!isPlayer) HairSolver::CleanupActor(actorID);
			if (reHidPartitions > 0 && !a_actor->IsDead()) {
				if (isPlayer) HairSolver::CleanupActor(actorID);
				RE::ActorQueueNiNodeUpdate(a_actor, false);
			} else if (isPlayer && !a_fromRetry && !discovery.allGeoms.empty()) {
				if (auto* player = RE::PlayerCharacter::GetSingleton()) {
					InspectSmpHairAndStartProbe(player, discovery.allGeoms, "UNEQUIPPED");
				}
			}
			return;
		}

		if (!isPlayer && discovery.allGeoms.empty()) {
			CleanupActorState(actorID, "UpdateActorHeadgear:NoHairGeoms", false);
			return;
		}

		const bool preHoodCullMode = state.isPreHood && !state.isForceOpen && (Settings::GetHoodHairMode() == 1);
		const auto fitFp = ComputeFitFingerprint(a_actor, state.activeHeadgear, state.circlet);

		RE::FormID  previousHeadgearID = 0;
		std::size_t prunedRecords = 0;
		{
			std::scoped_lock lock(g_trackerMutex);
			auto&            track = g_actorTrackers[actorID];
			prunedRecords = PruneDetachedHairRecords(track, a_actor, discovery.allGeoms);
			previousHeadgearID = track.activeHeadgearFormID;
			track.activeHeadgearFormID = fitGear->GetFormID();
			track.activeCircletFormID = (state.circlet && state.circlet != fitGear) ? state.circlet->GetFormID() : 0;
			track.activeHeadgear3DFingerprint = fitFp;
			if (!preHoodCullMode) RestoreHoodCulledAccessories(track);

			track.trackedHairGeoms.clear();
			track.trackedHairGeoms.reserve(discovery.allGeoms.size());

			for (auto* geom : discovery.allGeoms) {
				if (ShouldKeepCulledAsHoodAccessory(geom, preHoodCullMode)) {
					if (!RE::GetAppCulled(geom)) RE::SetAppCulled(geom, true);
					RecordHoodCulledAccessory(track, geom);
					continue;
				}
				if (!state.activeHeadgear) {
					continue;  // a circlet alone does not hide hair: nothing to unhide or keep visible
				}
				track.trackedHairGeoms.emplace_back(geom);
				bool dMod = false, cMod = false;
				UnhideHairGeometry(&track, geom, faceNode, actorRoot, dMod, cMod);
			}
			track.openHeadgearActive = !track.trackedHairGeoms.empty();
		}

		if (prunedRecords > 0 && Settings::IsDebugLogging()) {
			logs::info(
				"  [HeadgearInspector] Actor 0x{:08X}: released {} record(s) of hair objects no longer in its 3D",
				actorID, prunedRecords);
		}

		if (isPlayer && !a_fromRetry && Settings::IsDebugLogging()) {
			for (auto* geom : discovery.allGeoms) {
				HairSolver::LogHairLayout(geom);
			}
		}

		if (discovery.allGeoms.empty()) {
			HairSolver::RestoreActorHair(actorID);
			{
				std::scoped_lock lock(g_trackerMutex);
				if (auto it = g_actorTrackers.find(actorID); it != g_actorTrackers.end()) {
					CancelHelmetRetry(it->second);
					if (isPlayer) ArmHairAttachWait(it->second, fitGear->GetFormID());
					else CancelHairAttachWait(it->second);
				}
			}
			return;
		}

		{
			std::scoped_lock lock(g_trackerMutex);
			if (auto it = g_actorTrackers.find(actorID); it != g_actorTrackers.end()) {
				CancelHairAttachWait(it->second);
			}
		}

		const bool fromHelmetRetry = a_fromRetry && !(a_reason && std::string_view(a_reason) == "Retry:HairAttach");

		const auto outcome = HairSolver::ApplyAntiClipping(
			a_actor,
			state.activeHeadgear,
			state.circlet,
			faceNode,
			discovery.allGeoms,
			state.isPreHood,
			state.isForceOpen,
			state.hasBodySlot);

		if (outcome == HairSolver::SolveOutcome::kDegradedToHidden) {
			HairSolver::RestoreActorHair(actorID);
			std::uint32_t reHidPartitions = 0;
			{
				std::scoped_lock lock(g_trackerMutex);
				if (auto it = g_actorTrackers.find(actorID); it != g_actorTrackers.end()) {
					auto& track = it->second;
					CancelHelmetRetry(track);
					ClearTrackedHairGeoms(track);
					track.activeHeadgearFormID = 0;
					track.activeCircletFormID = 0;
					track.activeHeadgear3DFingerprint = {};
					track.headgearHiddenByExternalMod = false;
					reHidPartitions = RehidePreviouslyUnhiddenHair(track);
					ClearHoodCulledAccessories(track);
					ClearUnhiddenRecords(track);
					if (!isPlayer) g_actorTrackers.erase(it);
				}
			}
			if (!isPlayer || reHidPartitions > 0) HairSolver::CleanupActor(actorID);
			if (reHidPartitions > 0 && !a_actor->IsDead()) RE::ActorQueueNiNodeUpdate(a_actor, false);
			return;
		}

		if (outcome == HairSolver::SolveOutcome::kAppliedHoodMode ||
		    outcome == HairSolver::SolveOutcome::kAppliedOpenHelmet) {
			if (outcome == HairSolver::SolveOutcome::kAppliedHoodMode) {
				std::scoped_lock lock(g_trackerMutex);
				if (auto it = g_actorTrackers.find(actorID); it != g_actorTrackers.end()) {
					auto& track = it->second;
					std::erase_if(track.trackedHairGeoms, [&](const RE::NiRefPtr<RE::NiTriBasedGeom>& a_ptr) {
						auto* geom = a_ptr.get();
						if (!geom || HairSolver::HasHeadBone(geom)) return false;
						if (!RE::GetAppCulled(geom)) RE::SetAppCulled(geom, true);
						RecordHoodCulledAccessory(track, geom);
						return true;
					});
					track.openHeadgearActive = !track.trackedHairGeoms.empty();
				}
			}
			{
				std::scoped_lock lock(g_trackerMutex);
				if (auto it = g_actorTrackers.find(actorID); it != g_actorTrackers.end()) {
					it->second.headgearHiddenByExternalMod = false;
					CancelHelmetRetry(it->second);
				}
			}
			if (isPlayer) {
				if (auto* player = RE::PlayerCharacter::GetSingleton()) {
					InspectSmpHairAndStartProbe(
						player,
						discovery.allGeoms,
						std::format("EQUIPPED '{}'", SafeStr(fitGear->fullName.GetFullName())));
				}
			}
			return;
		}

		// Helmet 3D returned 0 triangles (still streaming/attaching, or hidden by external mod)
		const bool fromBipedChange = a_reason && (std::string_view(a_reason).find("Biped3DChanged") != std::string_view::npos);
		if (!a_fromRetry && fromBipedChange) {
			HairSolver::RestoreActorHair(actorID);
			{
				std::scoped_lock lock(g_trackerMutex);
				if (auto it = g_actorTrackers.find(actorID); it != g_actorTrackers.end()) {
					it->second.openHeadgearActive = false;
					it->second.headgearHiddenByExternalMod = true;
					RestoreHoodCulledAccessories(it->second);
					CancelHelmetRetry(it->second);
				}
			}
			return;
		}

		std::uint32_t currentAttempts = 0;
		{
			std::scoped_lock lock(g_trackerMutex);
			auto&            track = g_actorTrackers[actorID];
			if (!fromHelmetRetry) {
				track.retryHeadgearFormID = fitGear->GetFormID();
				track.retryAttempts = 0;
				track.lastRetryTime = std::chrono::steady_clock::now();
				track.retryActive = true;
			}
			currentAttempts = track.retryAttempts;
		}

		if (!fromHelmetRetry) {
			if (previousHeadgearID != 0 && previousHeadgearID != fitGear->GetFormID()) {
				HairSolver::RestoreActorHair(actorID);
			}
		} else if (currentAttempts >= kMaxHelmetRetries) {
			{
				std::scoped_lock lock(g_trackerMutex);
				if (auto it = g_actorTrackers.find(actorID); it != g_actorTrackers.end()) {
					it->second.openHeadgearActive = false;
					it->second.headgearHiddenByExternalMod = true;
					RestoreHoodCulledAccessories(it->second);
					CancelHelmetRetry(it->second);
				}
			}
			HairSolver::RestoreActorHair(actorID);
			logs::warn("[HelmetRetry] Gave up after {} attempts — no helmet triangles extracted for actor 0x{:08X} '{}'; restored hair",
				kMaxHelmetRetries, actorID, SafeStr(fitGear->fullName.GetFullName()));
		}
	}
}
