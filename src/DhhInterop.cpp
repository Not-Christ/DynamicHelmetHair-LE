// SPDX-License-Identifier: GPL-3.0-or-later
// Protocol v2 Interop Server for DynamicHelmetHair_LE <-> DynamicHairPhysics_LE.

#include "pch.h"
#include "DhhInterop.h"

namespace DynamicHelmetHair::Interop
{
	namespace
	{
		std::atomic<bool> g_dhpPresent{ false };
		std::atomic<bool> g_interopActive{ false };
		std::atomic<bool> g_listenerRegistered{ false };

		std::mutex& GetMutex()
		{
			static auto* m = new std::mutex();
			return *m;
		}

		struct CachedPose
		{
			std::uint32_t                       headgearFormID{ 0 };
			std::string                         shapeName;
			std::uint32_t                       vertexCount{ 0 };
			std::vector<DhhDshInterop::Vec3POD> fittedHeadPositions;
			std::vector<DhhDshInterop::Vec3POD> fittedSkinPositions;
			std::vector<float>                  interiorPinWeights;
			bool                                isHoodMode{ false };
			bool                                hasHelmetShell{ false };
			DhhDshInterop::Vec3POD              helmetShellCenter{};
			DhhDshInterop::Vec3POD              helmetShellRadii{};
			float                               helmetRimMinZ{ -100.0f };
		};

		struct ActorInteropData
		{
			std::unordered_set<const void*>                claimedShapes;
			std::unordered_map<const void*, CachedPose>    cachedPoses;
		};

		std::unordered_map<RE::FormID, ActorInteropData>& GetActorMap()
		{
			static auto* m = new std::unordered_map<RE::FormID, ActorInteropData>();
			return *m;
		}

		void DispatchPoseLocked(RE::FormID a_actorID, const void* a_shape, const CachedPose& a_pose)
		{
			auto* messaging = SKSE::GetMessagingInterface();
			if (!messaging || !messaging->Dispatch || a_pose.vertexCount == 0) {
				return;
			}
			DhhDshInterop::ActorHeadgearPosePayload payload{};
			payload.actorFormID = a_actorID;
			payload.headgearFormID = a_pose.headgearFormID;
			payload.shapePtr = a_shape;
			payload.shapeName = a_pose.shapeName.c_str();
			payload.vertexCount = a_pose.vertexCount;
			payload.fittedHeadPositions = a_pose.fittedHeadPositions.empty() ? nullptr : a_pose.fittedHeadPositions.data();
			payload.fittedSkinPositions = a_pose.fittedSkinPositions.empty() ? nullptr : a_pose.fittedSkinPositions.data();
			payload.interiorPinWeights = a_pose.interiorPinWeights.empty() ? nullptr : a_pose.interiorPinWeights.data();
			payload.isHoodMode = a_pose.isHoodMode ? 1u : 0u;
			payload.hasHelmetShell = a_pose.hasHelmetShell ? 1u : 0u;
			payload.helmetShellCenter = a_pose.helmetShellCenter;
			payload.helmetShellRadii = a_pose.helmetShellRadii;
			payload.helmetRimMinZ = a_pose.helmetRimMinZ;

			messaging->Dispatch(
				SKSE::detail::g_pluginHandle,
				static_cast<std::uint32_t>(DhhDshInterop::MessageType::kActorHeadgearPoseUpdate),
				&payload,
				sizeof(payload),
				DhhDshInterop::kDshPluginName);
		}

		void MarkActive(std::uint32_t a_version, std::uint32_t a_caps)
		{
			const bool wasActive = g_interopActive.exchange(true, std::memory_order_acq_rel);
			if (!wasActive) {
				logs::info("[Interop] DynamicHairPhysics Protocol v{} handshake active (caps=0x{:08X})", a_version, a_caps);
			}
		}

		void OnDhpMessage(SKSEMessagingInterface::Message* a_msg)
		{
			if (!a_msg) return;

			switch (static_cast<DhhDshInterop::MessageType>(a_msg->type)) {
			case DhhDshInterop::MessageType::kQueryInterop:
				if (a_msg->data && a_msg->dataLen >= sizeof(DhhDshInterop::HandshakePayload)) {
					const auto* p = static_cast<const DhhDshInterop::HandshakePayload*>(a_msg->data);
					if (p->version == DhhDshInterop::kProtocolVersion &&
					    p->structSize >= sizeof(DhhDshInterop::HandshakePayload)) {
						MarkActive(p->version, p->capabilities);
						if (auto* messaging = SKSE::GetMessagingInterface(); messaging && messaging->Dispatch) {
							DhhDshInterop::HandshakePayload reply{};
							messaging->Dispatch(
								SKSE::detail::g_pluginHandle,
								static_cast<std::uint32_t>(DhhDshInterop::MessageType::kInteropReady),
								&reply,
								sizeof(reply),
								DhhDshInterop::kDshPluginName);
						}
					}
				}
				break;

			case DhhDshInterop::MessageType::kInteropReady:
				if (a_msg->data && a_msg->dataLen >= sizeof(DhhDshInterop::HandshakePayload)) {
					const auto* p = static_cast<const DhhDshInterop::HandshakePayload*>(a_msg->data);
					if (p->version == DhhDshInterop::kProtocolVersion &&
					    p->structSize >= sizeof(DhhDshInterop::HandshakePayload)) {
						MarkActive(p->version, p->capabilities);
					}
				}
				break;

			case DhhDshInterop::MessageType::kActorInteropClaim:
				if (a_msg->data && a_msg->dataLen >= sizeof(DhhDshInterop::ActorInteropOwnershipPayload)) {
					const auto* p = static_cast<const DhhDshInterop::ActorInteropOwnershipPayload*>(a_msg->data);
					if (p->version == DhhDshInterop::kProtocolVersion && p->actorFormID != 0 && p->shapePtr != nullptr) {
						std::scoped_lock lock(GetMutex());
						GetActorMap()[p->actorFormID].claimedShapes.insert(p->shapePtr);
					}
				}
				break;

			case DhhDshInterop::MessageType::kActorInteropRelease:
				if (a_msg->data && a_msg->dataLen >= sizeof(DhhDshInterop::ActorInteropOwnershipPayload)) {
					const auto* p = static_cast<const DhhDshInterop::ActorInteropOwnershipPayload*>(a_msg->data);
					if (p->version == DhhDshInterop::kProtocolVersion && p->actorFormID != 0) {
						std::scoped_lock lock(GetMutex());
						if (auto it = GetActorMap().find(p->actorFormID); it != GetActorMap().end()) {
							if (p->shapePtr == nullptr) {
								it->second.claimedShapes.clear();
							} else {
								it->second.claimedShapes.erase(p->shapePtr);
							}
						}
					}
				}
				break;

			case DhhDshInterop::MessageType::kRequestActorPoseResend:
				if (a_msg->data && a_msg->dataLen >= sizeof(DhhDshInterop::ActorPoseResendPayload)) {
					const auto* p = static_cast<const DhhDshInterop::ActorPoseResendPayload*>(a_msg->data);
					if (p->version == DhhDshInterop::kProtocolVersion && p->actorFormID != 0) {
						const RE::FormID actorID = p->actorFormID;
						if (auto* taskIf = SKSE::GetTaskInterface()) {
							taskIf->AddTask([actorID]() {
								std::vector<std::pair<const void*, CachedPose>> copy;
								{
									std::scoped_lock lock(GetMutex());
									if (auto it = GetActorMap().find(actorID); it != GetActorMap().end()) {
										copy.reserve(it->second.cachedPoses.size());
										for (const auto& [sh, pose] : it->second.cachedPoses) {
											copy.emplace_back(sh, pose);
										}
									}
								}
								for (const auto& [sh, pose] : copy) {
									DispatchPoseLocked(actorID, sh, pose);
								}
							});
						}
					}
				}
				break;

			default:
				break;
			}
		}
	}

	void InitializeAtPostLoad()
	{
		const bool present = (::GetModuleHandleA("DynamicHairPhysics.dll") != nullptr);
		g_dhpPresent.store(present, std::memory_order_release);
		if (!present) {
			return;
		}
		if (auto* messaging = SKSE::GetMessagingInterface(); messaging && messaging->RegisterListener) {
			if (messaging->RegisterListener(SKSE::detail::g_pluginHandle, DhhDshInterop::kDshPluginName, OnDhpMessage)) {
				g_listenerRegistered.store(true, std::memory_order_release);
				logs::info("[Interop] Registered Protocol v{} listener for '{}'", DhhDshInterop::kProtocolVersion, DhhDshInterop::kDshPluginName);
			}
		}
	}

	void InitializeAtPostPostLoad()
	{
		if (!g_dhpPresent.load(std::memory_order_acquire) ||
		    !g_listenerRegistered.load(std::memory_order_acquire)) {
			return;
		}
		if (auto* messaging = SKSE::GetMessagingInterface(); messaging && messaging->Dispatch) {
			DhhDshInterop::HandshakePayload payload{};
			messaging->Dispatch(
				SKSE::detail::g_pluginHandle,
				static_cast<std::uint32_t>(DhhDshInterop::MessageType::kQueryInterop),
				&payload,
				sizeof(payload),
				DhhDshInterop::kDshPluginName);
		}
	}

	bool IsInteropActive() noexcept
	{
		return g_interopActive.load(std::memory_order_acquire);
	}

	bool QueryOriginalRestPose(
		RE::FormID                 a_actorFormID,
		const RE::NiTriBasedGeom*  a_shape,
		const void*                a_expectedGeomDataPtr,
		std::uint32_t              a_vertexCount,
		std::vector<RE::NiPoint3>& a_outPositions)
	{
		if (!IsInteropActive() || a_actorFormID == 0 || !a_shape || a_vertexCount == 0) {
			return false;
		}
		auto* messaging = SKSE::GetMessagingInterface();
		if (!messaging || !messaging->Dispatch) {
			return false;
		}
		std::vector<DhhDshInterop::Vec3POD> buf(a_vertexCount);
		DhhDshInterop::OriginalRestPoseQueryPayload payload{};
		payload.actorFormID = a_actorFormID;
		payload.shapePtr = a_shape;
		payload.expectedDynamicDataPtr = a_expectedGeomDataPtr;
		payload.vertexCount = a_vertexCount;
		payload.outSkinPositions = buf.data();
		payload.outHandled = 0;

		messaging->Dispatch(
			SKSE::detail::g_pluginHandle,
			static_cast<std::uint32_t>(DhhDshInterop::MessageType::kQueryOriginalRestPose),
			&payload,
			sizeof(payload),
			DhhDshInterop::kDshPluginName);

		if (payload.outHandled == 0) {
			return false;
		}
		a_outPositions.resize(a_vertexCount);
		for (std::uint32_t i = 0; i < a_vertexCount; ++i) {
			a_outPositions[i] = { buf[i].x, buf[i].y, buf[i].z };
		}
		return true;
	}

	bool IsShapeClaimed(RE::FormID a_actorFormID, const RE::NiTriBasedGeom* a_shape) noexcept
	{
		if (!IsInteropActive() || a_actorFormID == 0 || !a_shape) {
			return false;
		}
		std::scoped_lock lock(GetMutex());
		const auto       it = GetActorMap().find(a_actorFormID);
		return it != GetActorMap().end() && it->second.claimedShapes.contains(a_shape);
	}

	void BroadcastPoseUpdate(PoseUpdateInput&& a_pose)
	{
		if (!IsInteropActive() || a_pose.actorFormID == 0 || !a_pose.shape || a_pose.vertexCount == 0) {
			return;
		}
		CachedPose cached;
		cached.headgearFormID = a_pose.headgearFormID;
		cached.shapeName = a_pose.shapeName ? a_pose.shapeName : "";
		cached.vertexCount = a_pose.vertexCount;
		cached.fittedHeadPositions = std::move(a_pose.fittedHeadPositions);
		cached.fittedSkinPositions = std::move(a_pose.fittedSkinPositions);
		cached.interiorPinWeights = std::move(a_pose.interiorPinWeights);
		cached.isHoodMode = a_pose.isHoodMode;
		cached.hasHelmetShell = a_pose.hasHelmetShell;
		cached.helmetShellCenter = a_pose.helmetShellCenter;
		cached.helmetShellRadii = a_pose.helmetShellRadii;
		cached.helmetRimMinZ = a_pose.helmetRimMinZ;

		{
			std::scoped_lock lock(GetMutex());
			GetActorMap()[a_pose.actorFormID].cachedPoses.insert_or_assign(a_pose.shape, cached);
		}
		DispatchPoseLocked(a_pose.actorFormID, a_pose.shape, cached);
	}

	void BroadcastActorCleared(RE::FormID a_actorFormID, std::uint32_t a_reasonFlags)
	{
		if (a_actorFormID == 0) return;
		{
			std::scoped_lock lock(GetMutex());
			if (auto it = GetActorMap().find(a_actorFormID); it != GetActorMap().end()) {
				it->second.cachedPoses.clear();
				it->second.claimedShapes.clear();
			}
		}
		if (!IsInteropActive()) {
			return;
		}
		if (auto* messaging = SKSE::GetMessagingInterface(); messaging && messaging->Dispatch) {
			DhhDshInterop::ActorHeadgearClearedPayload payload{};
			payload.actorFormID = a_actorFormID;
			payload.reasonFlags = a_reasonFlags;
			messaging->Dispatch(
				SKSE::detail::g_pluginHandle,
				static_cast<std::uint32_t>(DhhDshInterop::MessageType::kActorHeadgearCleared),
				&payload,
				sizeof(payload),
				DhhDshInterop::kDshPluginName);
		}
	}

	void ClearAll()
	{
		std::scoped_lock lock(GetMutex());
		GetActorMap().clear();
	}
}
