// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 hasaryo (Skyrim LE backport)

#include "pch.h"
#include "DhhInterop.h"
#include "HairSolver.h"
#include "HeadgearInspector.h"
#include "SMFMenu.h"
#include "Settings.h"

namespace
{
	constexpr std::uint32_t kPluginVersion = 0x01040000u;
	constexpr const char*   kPluginVersionStr = "1.4.0";
	constexpr const char*   kPluginName = "DynamicHelmetHair";

	void OnSKSEMessage(SKSEMessagingInterface::Message* a_msg)
	{
		if (!a_msg) {
			return;
		}

		switch (a_msg->type) {
		case SKSEMessagingInterface::kMessage_PostLoad:
			logs::info("SKSE event: kMessage_PostLoad");
			// Capture real main thread here (kMessage_DataLoaded runs on Skyrim LE's background data-loader thread)
			DynamicHelmetHair::HairSolver::NoteMainThread();
			DynamicHelmetHair::Interop::InitializeAtPostLoad();
			if (DynamicHelmetHair::Po3Tweaks::ResolveDeferred()) {
				logs::info("Resolved required dependency po3_Tweaks.dll -> GetFormEditorID");
			} else {
				logs::warn("po3_Tweaks.dll not yet resolved on kMessage_PostLoad; will re-verify on kMessage_DataLoaded");
			}
			break;

		case SKSEMessagingInterface::kMessage_PostPostLoad:
			logs::info("SKSE event: kMessage_PostPostLoad");
			DynamicHelmetHair::Interop::InitializeAtPostPostLoad();
			break;

		case SKSEMessagingInterface::kMessage_DataLoaded:
			logs::info("SKSE event: kMessage_DataLoaded");
			if (!DynamicHelmetHair::Po3Tweaks::ResolveDeferred()) {
				logs::error("========================================================================");
				logs::error("REQUIRED DEPENDENCY MISSING: po3_Tweaks.dll (LE) was not found!");
				logs::error("EditorID heuristics (hoods, wigs, sForceHideHair/sForceShowHair) will be");
				logs::error("degraded. Please install po3_Tweaks for Skyrim LE.");
				logs::error("========================================================================");
			}
			DynamicHelmetHair::HeadgearInspector::Register();
			DynamicHelmetHair::SMFMenu::Register();
			break;

		case SKSEMessagingInterface::kMessage_PreLoadGame:
			logs::info("SKSE event: kMessage_PreLoadGame");
			DynamicHelmetHair::HeadgearInspector::OnPreLoadGame();
			break;

		case SKSEMessagingInterface::kMessage_PostLoadGame:
			logs::info("SKSE event: kMessage_PostLoadGame (success={})", a_msg->data != nullptr);
			if (a_msg->data != nullptr) {
				DynamicHelmetHair::HeadgearInspector::OnPostLoadGame();
			}
			break;

		case SKSEMessagingInterface::kMessage_NewGame:
			logs::info("SKSE event: kMessage_NewGame");
			DynamicHelmetHair::HeadgearInspector::OnNewGame();
			break;

		default:
			break;
		}
	}

	bool Papyrus_GetEnabled(RE::StaticFunctionTag*)
	{
		return DynamicHelmetHair::Settings::IsEnabled();
	}

	void Papyrus_SetEnabled(RE::StaticFunctionTag*, bool a_enabled)
	{
		DynamicHelmetHair::HeadgearInspector::SetModEnabled(a_enabled);
	}

	bool Papyrus_GetEnableNPCs(RE::StaticFunctionTag*)
	{
		return DynamicHelmetHair::Settings::IsEnableNPCs();
	}

	void Papyrus_SetEnableNPCs(RE::StaticFunctionTag*, bool a_enabled)
	{
		DynamicHelmetHair::HeadgearInspector::SetEnableNPCs(a_enabled);
	}

	bool Papyrus_GetFollowersOnly(RE::StaticFunctionTag*)
	{
		return DynamicHelmetHair::Settings::IsFollowersOnly();
	}

	void Papyrus_SetFollowersOnly(RE::StaticFunctionTag*, bool a_followersOnly)
	{
		DynamicHelmetHair::HeadgearInspector::SetFollowersOnly(a_followersOnly);
	}

	bool RegisterPapyrusFunctions(RE::BSScript::IVirtualMachine* a_vm)
	{
		if (!a_vm) {
			return false;
		}
		a_vm->RegisterStaticBoolGetter("GetEnabled", "DynamicHelmetHair", Papyrus_GetEnabled);
		a_vm->RegisterStaticBoolSetter("SetEnabled", "DynamicHelmetHair", Papyrus_SetEnabled);
		a_vm->RegisterStaticBoolGetter("GetEnableNPCs", "DynamicHelmetHair", Papyrus_GetEnableNPCs);
		a_vm->RegisterStaticBoolSetter("SetEnableNPCs", "DynamicHelmetHair", Papyrus_SetEnableNPCs);
		a_vm->RegisterStaticBoolGetter("GetFollowersOnly", "DynamicHelmetHair", Papyrus_GetFollowersOnly);
		a_vm->RegisterStaticBoolSetter("SetFollowersOnly", "DynamicHelmetHair", Papyrus_SetFollowersOnly);
		logs::info("Registered 6 Papyrus native functions on 'DynamicHelmetHair' (kFunctionFlag_NoWait)");
		return true;
	}

	// SKSE 1.7.3 (PluginAPI.h) passes a VMClassRegistry* to the Register callback;
	// DHH's RE::BSScript::IVirtualMachine is that same registry object (SE naming).
	bool RegisterPapyrusFunctionsAdapter(VMClassRegistry* a_registry)
	{
		return RegisterPapyrusFunctions(reinterpret_cast<RE::BSScript::IVirtualMachine*>(a_registry));
	}
}

// For other plugins that fit hair under headgear (Weapon and Armor Destruction): true when this plugin fits this actor's
// hair under open helmets, so they can leave it alone. Main thread only. The answer changes with the user's settings.
// Find it with GetProcAddress(GetModuleHandleA("DynamicHelmetHair.dll"), "DHH_IsHandlingActor"); keep the name and signature.
extern "C" __declspec(dllexport) bool DHH_IsHandlingActor(RE::Actor* a_actor)
{
	return DynamicHelmetHair::HeadgearInspector::HandlesActor(a_actor);
}

extern "C" __declspec(dllexport) bool SKSEPlugin_Query(const SKSEInterface* a_skse, PluginInfo* a_info)
{
	if (!a_skse || !a_info) {
		return false;
	}

	a_info->infoVersion = PluginInfo::kInfoVersion;
	a_info->name = kPluginName;
	a_info->version = kPluginVersion;

	// Hard rule (AGENTS.md): Skyrim LE 1.9.32.0.8 runtimeVersion == 0x09200000 and !isEditor
	if (a_skse->isEditor) {
		return false;
	}
	if (a_skse->runtimeVersion != SKSE::RUNTIME_LE_1_9_32_0) {
		return false;
	}
	return true;
}

extern "C" __declspec(dllexport) bool SKSEPlugin_Load(const SKSEInterface* a_skse)
{
	if (!a_skse || a_skse->isEditor || a_skse->runtimeVersion != SKSE::RUNTIME_LE_1_9_32_0) {
		return false;
	}

	if (!SKSE::Init(a_skse, kPluginName)) {
		return false;
	}

	logs::info(
		"{} v{} (Skyrim LE 1.9.32.0.8) loaded | runtimeVersion=0x{:08X}",
		kPluginName,
		kPluginVersionStr,
		a_skse->runtimeVersion);

	DynamicHelmetHair::Settings::Load();
	DynamicHelmetHair::Settings::ApplyFSMPConfigCompatibility();

	if (!SKSE::RegisterMessagingListener(OnSKSEMessage)) {
		logs::error("Failed to register SKSE messaging listener");
		return false;
	}
	logs::info("Registered SKSE messaging listener");

	if (auto* papyrus = static_cast<SKSEPapyrusInterface*>(a_skse->QueryInterface(kInterface_Papyrus))) {
		if (!papyrus->Register(RegisterPapyrusFunctionsAdapter)) {
			logs::warn("Failed to register Papyrus native functions");
		}
	} else {
		logs::warn("SKSEPapyrusInterface returned null");
	}

	return true;
}
