// SPDX-License-Identifier: GPL-3.0-or-later
// Protocol v2 Interop Server for DynamicHelmetHair_LE <-> DynamicHairPhysics_LE.

#pragma once

#include "DHHInteropProtocol.h"
#include "pch.h"

namespace DynamicHelmetHair::Interop
{
	struct PoseUpdateInput
	{
		RE::FormID                     actorFormID{ 0 };
		RE::FormID                     headgearFormID{ 0 };
		const RE::NiTriBasedGeom*      shape{ nullptr };
		const char*                    shapeName{ nullptr };
		std::uint32_t                  vertexCount{ 0 };
		std::vector<DhhDshInterop::Vec3POD> fittedHeadPositions;
		std::vector<DhhDshInterop::Vec3POD> fittedSkinPositions;
		std::vector<float>                  interiorPinWeights;
		bool                           isHoodMode{ false };
		bool                           hasHelmetShell{ false };
		DhhDshInterop::Vec3POD         helmetShellCenter{};
		DhhDshInterop::Vec3POD         helmetShellRadii{};
		float                          helmetRimMinZ{ -100.0f };
	};

	void InitializeAtPostLoad();
	void InitializeAtPostPostLoad();
	[[nodiscard]] bool IsInteropActive() noexcept;

	// Synchronous rest-pose query to DHP_LE before DHH_LE snapshots originalPositions.
	// Returns true and fills a_outPositions when DHP_LE supplies pristine vanilla vertices.
	bool QueryOriginalRestPose(
		RE::FormID                 a_actorFormID,
		const RE::NiTriBasedGeom*  a_shape,
		const void*                a_expectedGeomDataPtr,
		std::uint32_t              a_vertexCount,
		std::vector<RE::NiPoint3>& a_outPositions);

	[[nodiscard]] bool IsShapeClaimed(RE::FormID a_actorFormID, const RE::NiTriBasedGeom* a_shape) noexcept;
	void               BroadcastPoseUpdate(PoseUpdateInput&& a_pose);
	void               BroadcastActorCleared(RE::FormID a_actorFormID, std::uint32_t a_reasonFlags = 0);
	void               ClearAll();
}
