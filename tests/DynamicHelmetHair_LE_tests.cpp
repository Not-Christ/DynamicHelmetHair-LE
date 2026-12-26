// SPDX-License-Identifier: GPL-3.0-or-later
// Unit tests for DynamicHelmetHair_LE (FSMP config patcher, HeadgearAppearanceGuard, strip unrolling).

#include "pch.h"
#include "HairBaseTracking.h"
#include "HeadgearAppearanceGuard.h"
#include "Settings.h"

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace
{
	std::string ReadAll(const std::filesystem::path& p)
	{
		std::ifstream in(p, std::ios::binary);
		assert(in.is_open());
		return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	}

	void WriteAll(const std::filesystem::path& p, const std::string& s)
	{
		std::filesystem::create_directories(p.parent_path());
		std::ofstream out(p, std::ios::binary | std::ios::trunc);
		assert(out.is_open());
		out.write(s.data(), static_cast<std::streamsize>(s.size()));
	}

	void TestFSMPConfigPatcher()
	{
		namespace fs = std::filesystem;
		const fs::path tempRoot = fs::temp_directory_path() / "dhh_le_fsmp_test";
		std::error_code ec;
		fs::remove_all(tempRoot, ec);

		const fs::path cfgDir = tempRoot / "Data/SKSE/Plugins/hdtSkinnedMeshConfigs";

		// 1. Safe no-op when files do not exist
		DynamicHelmetHair::Settings::SetFixFSMPHairPhysics(true);
		DynamicHelmetHair::Settings::ApplyFSMPConfigCompatibility(tempRoot.string());
		assert(!fs::exists(cfgDir));

		// 2. Patch configs.json (true -> false + insert missing hideSMPHairWhenInvisible),
		//    userconfigs.json (1 -> false, no insert),
		//    configs.xml (hyphenated true -> false, camelCase hideSMPHairWhenInvisible 1 -> false)
		WriteAll(cfgDir / "configs.json",
			"{\n  \"smp\": {\n    \"disableSMPHairWhenWigEquipped\": true\n  }\n}\n");
		WriteAll(cfgDir / "userconfigs.json",
			"{\n  \"smp\": {\n    \"disableSMPHairWhenWigEquipped\": 1\n  }\n}\n");
		WriteAll(cfgDir / "configs.xml",
			"<configs>\n  <smp>\n    <disable-smp-hair-when-wig-equipped>true</disable-smp-hair-when-wig-equipped>\n"
			"    <hideSMPHairWhenInvisible>1</hideSMPHairWhenInvisible>\n  </smp>\n</configs>\n");

		DynamicHelmetHair::Settings::ApplyFSMPConfigCompatibility(tempRoot.string());

		const std::string jsonOut = ReadAll(cfgDir / "configs.json");
		assert(jsonOut.find("\"disableSMPHairWhenWigEquipped\": false") != std::string::npos);
		assert(jsonOut.find("\"hideSMPHairWhenInvisible\": false") != std::string::npos);

		const std::string userJsonOut = ReadAll(cfgDir / "userconfigs.json");
		assert(userJsonOut.find("\"disableSMPHairWhenWigEquipped\": false") != std::string::npos);
		assert(userJsonOut.find("hideSMPHairWhenInvisible") == std::string::npos);

		const std::string xmlOut = ReadAll(cfgDir / "configs.xml");
		assert(xmlOut.find("<disable-smp-hair-when-wig-equipped>false</disable-smp-hair-when-wig-equipped>") != std::string::npos);
		assert(xmlOut.find("<hideSMPHairWhenInvisible>false</hideSMPHairWhenInvisible>") != std::string::npos);

		// 3. XML insert-if-missing under <smp>
		WriteAll(cfgDir / "configs.xml", "<configs>\n  <smp>\n  </smp>\n</configs>\n");
		DynamicHelmetHair::Settings::ApplyFSMPConfigCompatibility(tempRoot.string());
		const std::string xmlInserted = ReadAll(cfgDir / "configs.xml");
		assert(xmlInserted.find("<disableSMPHairWhenWigEquipped>false</disableSMPHairWhenWigEquipped>") != std::string::npos);

		fs::remove_all(tempRoot, ec);
		std::cout << "[PASS] TestFSMPConfigPatcher\n";
	}

	void TestHeadgearAppearanceGuard()
	{
		struct FakeAddon { int id; };
		struct FakeArmor { int id; };
		struct FakeObj {
			const FakeArmor* item;
			const FakeAddon* addon;
			void*            partClone;
		};

		FakeArmor helm{ 1 };
		FakeArmor other{ 2 };
		FakeAddon ownAddon{ 10 };
		FakeAddon foreignAddon{ 20 };
		int       dummyNode = 1;

		auto owns = [&](const FakeAddon* a) { return a == &ownAddon; };

		// Own addon -> not replaced
		std::vector<FakeObj> v1{ { &helm, &ownAddon, &dummyNode } };
		assert(!DynamicHelmetHair::Compatibility::AppearanceReplaced(v1, &helm, owns));

		// Foreign addon with live clone -> replaced
		std::vector<FakeObj> v2{ { &helm, &foreignAddon, &dummyNode } };
		assert(DynamicHelmetHair::Compatibility::AppearanceReplaced(v2, &helm, owns));

		// Foreign addon with null clone (streaming) -> unknown, not replaced
		std::vector<FakeObj> v3{ { &helm, &foreignAddon, nullptr } };
		assert(!DynamicHelmetHair::Compatibility::AppearanceReplaced(v3, &helm, owns));

		// Different item -> not replaced
		std::vector<FakeObj> v4{ { &other, &foreignAddon, &dummyNode } };
		assert(!DynamicHelmetHair::Compatibility::AppearanceReplaced(v4, &helm, owns));

		std::cout << "[PASS] TestHeadgearAppearanceGuard\n";
	}

	void TestNiTriStripsUnroll()
	{
		// Strip: [0, 1, 2, 3, 3, 4] -> triangles:
		// i=0 (even): (0, 1, 2)
		// i=1 (odd):  (1, 3, 2) (alternating winding!)
		// i=2 (even): (2, 3, 3) -> degenerate, skipped
		// i=3 (odd):  (3, 4, 3) -> degenerate, skipped
		const std::uint16_t strip[] = { 0, 1, 2, 3, 3, 4 };
		const std::uint16_t len = 6;
		std::vector<std::array<std::uint16_t, 3>> tris;
		for (std::uint16_t i = 0; i + 2 < len; ++i) {
			const std::uint16_t a = strip[i];
			const std::uint16_t b = (i & 1u) ? strip[i + 2] : strip[i + 1];
			const std::uint16_t c = (i & 1u) ? strip[i + 1] : strip[i + 2];
			if (a == b || b == c || a == c) {
				continue;
			}
			tris.push_back({ a, b, c });
		}
		assert(tris.size() == 2);
		assert((tris[0] == std::array<std::uint16_t, 3>{ 0, 1, 2 }));
		assert((tris[1] == std::array<std::uint16_t, 3>{ 1, 3, 2 }));
		std::cout << "[PASS] TestNiTriStripsUnroll\n";
	}

	void TestCircletSettings()
	{
		DynamicHelmetHair::Settings::ResetToDefaults();
		assert(DynamicHelmetHair::Settings::GetCircletMode() == 0);
		assert(std::abs(DynamicHelmetHair::Settings::GetCircletFeatherHeight() - 3.0f) < 1e-4f);

		DynamicHelmetHair::Settings::SetCircletMode(1);
		assert(DynamicHelmetHair::Settings::GetCircletMode() == 1);
		DynamicHelmetHair::Settings::SetCircletMode(2);
		assert(DynamicHelmetHair::Settings::GetCircletMode() == 2);
		DynamicHelmetHair::Settings::SetCircletMode(-5);
		assert(DynamicHelmetHair::Settings::GetCircletMode() == 0);
		DynamicHelmetHair::Settings::SetCircletMode(99);
		assert(DynamicHelmetHair::Settings::GetCircletMode() == 2);

		DynamicHelmetHair::Settings::SetCircletFeatherHeight(4.5f);
		assert(std::abs(DynamicHelmetHair::Settings::GetCircletFeatherHeight() - 4.5f) < 1e-4f);
		DynamicHelmetHair::Settings::SetCircletFeatherHeight(-2.0f);
		assert(std::abs(DynamicHelmetHair::Settings::GetCircletFeatherHeight() - 0.0f) < 1e-4f);
		DynamicHelmetHair::Settings::SetCircletFeatherHeight(25.0f);
		assert(std::abs(DynamicHelmetHair::Settings::GetCircletFeatherHeight() - 10.0f) < 1e-4f);

		DynamicHelmetHair::Settings::ResetToDefaults();
		assert(DynamicHelmetHair::Settings::GetCircletMode() == 0);
		assert(std::abs(DynamicHelmetHair::Settings::GetCircletFeatherHeight() - 3.0f) < 1e-4f);
		assert(DynamicHelmetHair::Settings::IsEaseHairAtOpenings() == true);
		assert(DynamicHelmetHair::Settings::IsHoodHairPhysics() == true);

		DynamicHelmetHair::Settings::SetEaseHairAtOpenings(false);
		DynamicHelmetHair::Settings::SetHoodHairPhysics(false);
		assert(DynamicHelmetHair::Settings::IsEaseHairAtOpenings() == false);
		assert(DynamicHelmetHair::Settings::IsHoodHairPhysics() == false);

		DynamicHelmetHair::Settings::ResetToDefaults();
		assert(DynamicHelmetHair::Settings::IsEaseHairAtOpenings() == true);
		assert(DynamicHelmetHair::Settings::IsHoodHairPhysics() == true);
		std::cout << "[PASS] TestCircletAndV140Settings\n";
	}

	void TestHairBaseTracking()
	{
		using namespace DynamicHelmetHair::HairBase;
		struct Pt { float x, y, z; };
		std::vector<Pt> orig{
			{ 0.0f, 0.0f, 0.0f },
			{ 4.0f, 0.0f, 0.0f },
			{ 0.0f, 5.0f, 0.0f },
			{ 0.0f, 0.0f, 6.0f },
			{ 2.0f, 3.0f, 4.0f },
			{ -1.0f, 2.0f, 3.0f }
		};
		auto fitted = orig;
		fitted[1].x = 3.2f;
		fitted[4].z = 3.1f;

		// 1. CheckedVertices covers first, middle, last
		const auto chk = CheckedVertices(orig.size());
		assert(chk[0] == 0 && chk[1] == 3 && chk[2] == 5);

		// 2. Unchanged buffer -> kOurFit
		TakenFit<Pt> taken;
		auto         trackedOrig = orig;
		assert(InspectBuffer(fitted, fitted, true, trackedOrig, taken) == BufferContents::kOurFit);

		// 3. Engine overwrite back to original -> kSameOriginal
		assert(InspectBuffer(orig, fitted, true, trackedOrig, taken) == BufferContents::kSameOriginal);

		// 4. Another mod translates original hair -> kNewOriginal and updates trackedOrig
		std::vector<Pt> shifted = orig;
		for (auto& p : shifted) { p.x += 1.5f; p.y -= 0.75f; p.z += 2.0f; }
		assert(InspectBuffer(shifted, fitted, true, trackedOrig, taken) == BufferContents::kNewOriginal);
		assert(SamePositions(trackedOrig, shifted));
		assert(!taken.Active());

		// 5. Another mod took our fit as rest and shifted it -> taken becomes active, PositionsToRestore returns real rest
		trackedOrig = orig;
		std::vector<Pt> shiftedFit = fitted;
		for (auto& p : shiftedFit) { p.z += 1.25f; }
		assert(InspectBuffer(shiftedFit, fitted, true, trackedOrig, taken) == BufferContents::kNewOriginal);
		assert(taken.Active());
		assert(SamePositions(PositionsToRestore(trackedOrig, taken), orig));

		std::cout << "[PASS] TestHairBaseTracking\n";
	}
}

int main()
{
	TestFSMPConfigPatcher();
	TestHeadgearAppearanceGuard();
	TestNiTriStripsUnroll();
	TestCircletSettings();
	TestHairBaseTracking();
	std::cout << "All DynamicHelmetHair_LE unit tests passed!\n";
	return 0;
}
