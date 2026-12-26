// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 hasaryo (Skyrim LE backport)

#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace DynamicHelmetHair::Settings
{
	void Load();
	bool Save();
	void ResetToDefaults();

	// Preserved 100% intact for classic 32-bit HDT-SMP (configs.xml) and modern LE FSMP/Thetys ports
	// (configs.json, userconfigs.json, configs.xml). Optional a_baseDir allows unit testing against fixtures.
	void ApplyFSMPConfigCompatibility(std::string_view a_baseDir = "");

	[[nodiscard]] bool         IsEnabled() noexcept;
	void                       SetEnabled(bool a_enabled) noexcept;
	[[nodiscard]] bool         IsEnableNPCs() noexcept;
	void                       SetEnableNPCs(bool a_enabled) noexcept;
	[[nodiscard]] bool         IsFollowersOnly() noexcept;
	void                       SetFollowersOnly(bool a_followersOnly) noexcept;
	[[nodiscard]] bool         IsEnableSMFMenu() noexcept;
	void                       SetEnableSMFMenu(bool a_enabled) noexcept;
	[[nodiscard]] float        GetMaxNPCDistance() noexcept;
	void                       SetMaxNPCDistance(float a_value) noexcept;
	[[nodiscard]] float        GetPushMargin() noexcept;
	void                       SetPushMargin(float a_value) noexcept;
	[[nodiscard]] float        GetSmpPushMargin() noexcept;
	void                       SetSmpPushMargin(float a_value) noexcept;
	[[nodiscard]] bool         IsLockCoveredSmpHair() noexcept;
	void                       SetLockCoveredSmpHair(bool a_enabled) noexcept;
	[[nodiscard]] float        GetSmpLockBlendDistance() noexcept;
	void                       SetSmpLockBlendDistance(float a_value) noexcept;
	[[nodiscard]] bool         IsCullCoveredSmpHair() noexcept;
	void                       SetCullCoveredSmpHair(bool a_enabled) noexcept;
	[[nodiscard]] float        GetCoveredHairCullDepth() noexcept;
	void                       SetCoveredHairCullDepth(float a_value) noexcept;
	[[nodiscard]] bool         IsCloseEarOpenings() noexcept;
	void                       SetCloseEarOpenings(bool a_enabled) noexcept;
	[[nodiscard]] bool         IsHideHairOutsideHelmet() noexcept;
	void                       SetHideHairOutsideHelmet(bool a_enabled) noexcept;
	[[nodiscard]] bool         IsEaseHairAtOpenings() noexcept;
	void                       SetEaseHairAtOpenings(bool a_enabled) noexcept;
	[[nodiscard]] float        GetRimFeatherHeight() noexcept;
	void                       SetRimFeatherHeight(float a_value) noexcept;
	[[nodiscard]] float        GetRimSlopeFactor() noexcept;
	void                       SetRimSlopeFactor(float a_value) noexcept;
	[[nodiscard]] std::int32_t GetHoodHairMode() noexcept;
	void                       SetHoodHairMode(std::int32_t a_mode) noexcept;
	[[nodiscard]] bool         IsHoodHairPhysics() noexcept;
	void                       SetHoodHairPhysics(bool a_enabled) noexcept;
	[[nodiscard]] float        GetHoodDrapeThresholdZ() noexcept;
	[[nodiscard]] float        GetHoodCutBottomOffsetZ() noexcept;
	[[nodiscard]] float        GetHoodCutBackOffsetY() noexcept;
	[[nodiscard]] float        GetHoodCutBackOffsetZ() noexcept;
	[[nodiscard]] float        GetHoodCutFarBackOffsetY() noexcept;
	// 0 = vanilla, 1 = circlet covers hair (hair tucked under it), 2 = circlet under hair (hair laid over it)
	[[nodiscard]] std::int32_t GetCircletMode() noexcept;
	void                       SetCircletMode(std::int32_t a_mode) noexcept;
	[[nodiscard]] float        GetCircletFeatherHeight() noexcept;
	void                       SetCircletFeatherHeight(float a_value) noexcept;
	[[nodiscard]] std::string  GetForceHideHairString();
	void                       SetForceHideHairString(std::string_view a_csv);
	[[nodiscard]] std::string  GetForceShowHairString();
	void                       SetForceShowHairString(std::string_view a_csv);
	[[nodiscard]] std::string  GetWigKeywordsString();
	void                       SetWigKeywordsString(std::string_view a_csv);
	[[nodiscard]] bool         MatchesForceHideHair(std::string_view a_name, std::string_view a_editorID);
	[[nodiscard]] bool         MatchesForceShowHair(std::string_view a_name, std::string_view a_editorID);
	[[nodiscard]] bool         MatchesCustomWigToken(std::string_view a_text);
	[[nodiscard]] bool         IsDebugLogging() noexcept;
	void                       SetDebugLogging(bool a_enabled) noexcept;
	[[nodiscard]] bool         IsFixFSMPHairPhysics() noexcept;
	void                       SetFixFSMPHairPhysics(bool a_enabled) noexcept;
}
