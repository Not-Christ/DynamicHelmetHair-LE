// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 hasaryo (Skyrim LE backport)

#pragma once

#include <cstdint>
#include <vector>

namespace DynamicHelmetHair::HairSolver
{
	enum class SolveOutcome : std::uint8_t
	{
		kNoHelmetGeometry,
		kAppliedOpenHelmet,
		kAppliedHoodMode,
		kDegradedToHidden
	};

	void InstallHooks();

	void               NoteMainThread() noexcept;
	[[nodiscard]] bool IsOnMainThread() noexcept;
	void               WarnIfOffMainThread(const char* a_where, RE::FormID a_actorID);

	[[nodiscard]] bool HasActiveDeformation() noexcept;

	void ClearBackupCache();
	void CleanupActor(RE::FormID a_actorID);
	void CleanupAllNPCs(RE::FormID a_playerFormID);

	[[nodiscard]] bool IsCollisionProxyGeometry(RE::NiTriBasedGeom* a_geom);
	[[nodiscard]] bool HasHeadBone(RE::NiTriBasedGeom* a_geom);
	[[nodiscard]] bool HasSmpPhysicsBones(RE::NiTriBasedGeom* a_geom);
	void               LogHairLayout(RE::NiTriBasedGeom* a_geom);

	// a_headgear: the open helmet or hood, or null when only a circlet is fitted. a_circlet: a worn circlet
	// (slot 42 only) to fit as iCircletMode says, or null.
	[[nodiscard]] SolveOutcome ApplyAntiClipping(
		RE::Actor*                              a_actor,
		RE::TESObjectARMO*                      a_headgear,
		RE::TESObjectARMO*                      a_circlet,
		RE::BSFaceGenNiNode*                    a_faceNode,
		const std::vector<RE::NiTriBasedGeom*>& a_hairGeoms,
		bool                                    a_isPreClassifiedHood,
		bool                                    a_forceOpenHelmet,
		bool                                    a_hasBodySlot);

	void RestoreActorHair(RE::FormID a_actorID);

	// True when another mod moved this actor's hair, or replaced or rewrote the buffers the fit was put in, since the
	// last fit: the hair needs fitting again. Cheap enough for every frame.
	[[nodiscard]] bool IsHairChangedByOtherMod(RE::FormID a_actorID);

	void ReapplyIfOverwritten(
		const char*          a_source,
		RE::BSFaceGenNiNode* a_faceNode,
		bool                 a_checkDismember);
}
