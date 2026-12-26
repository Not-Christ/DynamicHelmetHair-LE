// SPDX-License-Identifier: GPL-3.0-or-later
// Verified Skyrim LE (TESV.exe 1.9.32.0.8) ABI & NetImmerse/DX9 compatibility layer.
// Every address, vtable index, and 32-bit struct offset is verified via IDA / SKSE 1.7.3.

#pragma once

#include "RE_LE_Compat.h"

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <type_traits>
#include <vector>

namespace RE
{
	// =========================================================================
	// Gamebryo / NetImmerse Allocators (verified TESV.exe 1.9.32.0.8)
	// =========================================================================
	inline void* NiAllocate(std::size_t a_size) noexcept
	{
		using Fn = void*(__cdecl*)(std::size_t);
		return reinterpret_cast<Fn>(0x00B291B0)(a_size);
	}

	inline void NiFree(void* a_ptr) noexcept
	{
		if (!a_ptr) {
			return;
		}
		using Fn = void(__cdecl*)(void*);
		reinterpret_cast<Fn>(0x00B29230)(a_ptr);
	}

	// =========================================================================
	// Math Primitives (NiPoint3 operators, NiMatrix33, NiTransform and NiBound
	// are provided by RE_LE_Compat's NiObjects_LE.h — verified against SKSE
	// 1.7.3 NiTypes.h/NiObjects.h and TESV.exe 1.9.32.0.8: NiTransform is
	// NiMatrix33 rot +0x00, NiPoint3 pos +0x24, float scale +0x30 (0x34 bytes).
	// Do not redefine those types here.)
	// =========================================================================
	inline float Dot(const NiPoint3& a, const NiPoint3& b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
	inline NiPoint3 Cross(const NiPoint3& a, const NiPoint3& b) noexcept
	{
		return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
	}
	inline float SqrLength(const NiPoint3& a) noexcept { return a.x * a.x + a.y * a.y + a.z * a.z; }
	inline float Length(const NiPoint3& a) noexcept { return std::sqrt(SqrLength(a)); }
	inline float Axis(const NiPoint3& a, int i) noexcept { return i == 0 ? a.x : (i == 1 ? a.y : a.z); }

	// Replacement for the former local NiTransform::Invert(): RE_LE_Compat's
	// NiTransform::Invert(dest) divides by scale unguarded, so keep the
	// near-zero scale guard the original local type had.
	[[nodiscard]] inline NiTransform InvertTransform(const NiTransform& a_xf) noexcept
	{
		NiTransform inv{};
		const float invScale = (std::abs(a_xf.scale) > 1e-8f) ? (1.0f / a_xf.scale) : 1.0f;
		inv.rot = a_xf.rot.Transpose();
		inv.scale = invScale;
		const NiPoint3 neg{ -a_xf.pos.x, -a_xf.pos.y, -a_xf.pos.z };
		const NiPoint3 rotated = inv.rot * neg;
		inv.pos = rotated * invScale;
		return inv;
	}

	// =========================================================================
	// NetImmerse RTTI & Ref-Counting (verified SKSE 1.7.3 + IDA)
	// =========================================================================
	// NiRTTI is provided by RE_LE_Compat's NiObjects_LE.h (SKSE 1.7.3 NiRTTI.h).

	// Verified TESV.exe 1.9.32.0.8 NiRTTI globals (verified via IDA static initializers & SKSE 1.7.3 NiRTTI.cpp)
	namespace NiRTTIAddr
	{
		inline constexpr std::uintptr_t NiNode                    = 0x01B910F0;
		inline constexpr std::uintptr_t NiGeometry                = 0x01B9284C;
		inline constexpr std::uintptr_t NiTriBasedGeom            = 0x01B9286C;
		inline constexpr std::uintptr_t NiTriShape                = 0x01B91430;
		inline constexpr std::uintptr_t NiTriStrips               = 0x01B91440;
		inline constexpr std::uintptr_t NiTriShapeData            = 0x01B92550;
		inline constexpr std::uintptr_t NiTriStripsData           = 0x01B927D8;
		inline constexpr std::uintptr_t BSDismemberSkinInstance     = 0x01B924D8;
		inline constexpr std::uintptr_t NiStringExtraData           = 0x01B924E0;
		inline constexpr std::uintptr_t BSFaceGenNiNode             = 0x01B1DF44;
		inline constexpr std::uintptr_t BSFaceGenBaseMorphExtraData = 0x01B1DF04;
	}

	inline bool IsNiKindOf(const NiRTTI* a_rtti, const NiRTTI* a_target) noexcept
	{
		for (const NiRTTI* cur = a_rtti; cur != nullptr; cur = cur->parent) {
			if (cur == a_target) {
				return true;
			}
		}
		return false;
	}

	[[nodiscard]] inline const char* GetRTTIName(const NiRTTI* a_rtti) noexcept
	{
		return (a_rtti && a_rtti->name) ? a_rtti->name : "";
	}

	struct NiExtraData
	{
		void*         vtable;     // +0x00
		volatile long m_refCount; // +0x04
		const char*   m_pcName;   // +0x08

		void IncRef() noexcept { ::InterlockedIncrement(&m_refCount); }
		void DecRef() noexcept
		{
			if (::InterlockedDecrement(&m_refCount) == 0) {
				using DtorFn = void(__thiscall*)(NiExtraData*);
				auto* vt = *reinterpret_cast<void***>(this);
				reinterpret_cast<DtorFn>(vt[1])(this);
			}
		}

		[[nodiscard]] const NiRTTI* GetRTTI() const noexcept
		{
			using Fn = const NiRTTI*(__thiscall*)(const NiExtraData*);
			auto* vt = *reinterpret_cast<void* const* const*>(this);
			return reinterpret_cast<Fn>(vt[2])(this);
		}
		[[nodiscard]] const char* GetName() const noexcept { return m_pcName ? m_pcName : ""; }
	};
	static_assert(offsetof(NiExtraData, m_pcName) == 0x08);

	struct NiStringExtraData : public NiExtraData
	{
		char* m_pString; // +0x0C
	};
	static_assert(offsetof(NiStringExtraData, m_pString) == 0x0C);

	// Verified TESV.exe 1.9.32.0.8 @ 0x005A73A0 & SKSE 1.7.3 NiExtraData.h ("FOD" extra data)
	struct BSFaceGenBaseMorphExtraData : public NiExtraData
	{
		NiPoint3*     vertexData;       // +0x0C
		std::uint32_t modelVertexCount; // +0x10
		std::uint32_t vertexCount;      // +0x14
	};
	static_assert(offsetof(BSFaceGenBaseMorphExtraData, vertexData) == 0x0C);
	static_assert(offsetof(BSFaceGenBaseMorphExtraData, vertexCount) == 0x14);
	static_assert(sizeof(BSFaceGenBaseMorphExtraData) == 0x18);

	template <class T>
	class NiRefPtr
	{
	public:
		NiRefPtr() noexcept = default;
		explicit NiRefPtr(T* a_ptr) noexcept : _ptr(a_ptr)
		{
			if (_ptr) _ptr->IncRef();
		}
		NiRefPtr(const NiRefPtr& a_rhs) noexcept : _ptr(a_rhs._ptr)
		{
			if (_ptr) _ptr->IncRef();
		}
		NiRefPtr(NiRefPtr&& a_rhs) noexcept : _ptr(a_rhs._ptr) { a_rhs._ptr = nullptr; }
		~NiRefPtr() { reset(); }

		NiRefPtr& operator=(const NiRefPtr& a_rhs) noexcept
		{
			if (this != &a_rhs) {
				reset(a_rhs._ptr);
			}
			return *this;
		}
		NiRefPtr& operator=(NiRefPtr&& a_rhs) noexcept
		{
			if (this != &a_rhs) {
				reset();
				_ptr = a_rhs._ptr;
				a_rhs._ptr = nullptr;
			}
			return *this;
		}

		void reset(T* a_newPtr = nullptr) noexcept
		{
			if (a_newPtr == _ptr) {
				return;
			}
			if (a_newPtr) {
				a_newPtr->IncRef();
			}
			if (_ptr) {
				_ptr->DecRef();
			}
			_ptr = a_newPtr;
		}

		[[nodiscard]] T*   get() const noexcept { return _ptr; }
		[[nodiscard]] T*   operator->() const noexcept { return _ptr; }
		[[nodiscard]] explicit operator bool() const noexcept { return _ptr != nullptr; }

	private:
		T* _ptr{ nullptr };
	};

	class NiGeometry;
	class NiTriBasedGeom;
	class NiTriShape;
	class NiTriStrips;
	class BSFaceGenNiNode;

	// =========================================================================
	// NiAVObject / NiNode helpers (verified TESV.exe 1.9.32.0.8)
	// The types themselves come from RE_LE_Compat's NiObjects_LE.h (SKSE 1.7.3
	// NiObjects.h:182-185): m_parent +0x18, unk1C +0x1C, m_localTransform +0x20,
	// m_worldTransform +0x54, m_worldBound +0x88, m_flags +0x98, NiNode
	// m_children +0xA8 (NiTArray: m_data +0xAC, m_arrayBufLen +0xB0,
	// m_emptyRunStart +0xB2). NOTE: the former local NiAVObject definition in
	// this file omitted unk1C and therefore read the local/world transforms
	// and world bound 4 bytes early — that layout bug is fixed by using the
	// common types. The member helpers the DHH sources call are provided here
	// as free functions in RE:: (GetNiName/GetRTTI const overload/GetAppCulled/
	// SetAppCulled/AsTriBasedGeom/IsFaceGenNode/FindNiObjectByName).
	// =========================================================================
	[[nodiscard]] inline const char* GetNiName(const NiAVObject* a_obj) noexcept
	{
		return (a_obj && a_obj->m_name) ? a_obj->m_name : "";
	}

	// Const overload of RE::GetRTTI(NiAVObject*) from NiObjects_LE.h, whose
	// member GetRTTI() is non-const.
	[[nodiscard]] inline NiRTTI* GetRTTI(const NiAVObject* a_obj) noexcept
	{
		return a_obj ? const_cast<NiAVObject*>(a_obj)->GetRTTI() : nullptr;
	}

	[[nodiscard]] inline bool GetAppCulled(const NiAVObject* a_obj) noexcept
	{
		return a_obj && (a_obj->m_flags & 1u) != 0;
	}

	inline void SetAppCulled(NiAVObject* a_obj, bool a_culled) noexcept
	{
		if (!a_obj) {
			return;
		}
		if (a_culled) {
			a_obj->m_flags |= 1u;
		} else {
			a_obj->m_flags &= ~1u;
		}
	}

	[[nodiscard]] inline NiTriBasedGeom* AsTriBasedGeom(NiAVObject* a_obj) noexcept
	{
		if (!a_obj) {
			return nullptr;
		}
		return IsNiKindOf(GetRTTI(a_obj), reinterpret_cast<const NiRTTI*>(NiRTTIAddr::NiTriBasedGeom))
			? reinterpret_cast<NiTriBasedGeom*>(a_obj)
			: nullptr;
	}

	[[nodiscard]] inline bool IsFaceGenNode(const NiAVObject* a_obj) noexcept
	{
		return a_obj && IsNiKindOf(GetRTTI(a_obj), reinterpret_cast<const NiRTTI*>(NiRTTIAddr::BSFaceGenNiNode));
	}

	inline BSFaceGenBaseMorphExtraData* FindFaceGenBaseMorphExtraData(const NiAVObject* a_obj) noexcept
	{
		if (!a_obj) {
			return nullptr;
		}
		const std::uint16_t count = a_obj->m_extraData ? a_obj->m_extraDataLen : std::uint16_t{ 0 };
		const auto*         targetRTTI = reinterpret_cast<const NiRTTI*>(NiRTTIAddr::BSFaceGenBaseMorphExtraData);
		for (std::uint16_t i = 0; i < count; ++i) {
			if (auto* ed = a_obj->m_extraData[i]) {
				if (IsNiKindOf(ed->GetRTTI(), targetRTTI)) {
					return static_cast<BSFaceGenBaseMorphExtraData*>(ed);
				}
			}
		}
		return nullptr;
	}

	// Safe C++ recursive NiNode traversal (avoids vt[0x27] BSFixedString interning; verified m_children.m_data +0xAC, m_arrayBufLen +0xB0, m_emptyRunStart +0xB2 in NiObjects_LE.h)
	inline NiAVObject* FindNiObjectByName(NiAVObject* a_obj, const char* a_name, int a_depth = 0) noexcept
	{
		if (!a_obj || !a_name || !a_name[0] || a_depth > 16) {
			return nullptr;
		}
		if (a_obj->m_name && ::_stricmp(a_obj->m_name, a_name) == 0) {
			return a_obj;
		}
		if (auto* node = AsNiNode(a_obj)) {
			if (node->m_children.m_data && node->m_children.m_arrayBufLen > 0) {
				const std::uint16_t count = node->m_children.m_arrayBufLen;
				for (std::uint16_t i = 0; i < count; ++i) {
					if (auto* child = node->m_children.m_data[i]) {
						if (auto* found = FindNiObjectByName(child, a_name, a_depth + 1)) {
							return found;
						}
					}
				}
			}
		}
		return nullptr;
	}


	class BSFaceGenNiNode : public NiNode
	{
	public:
		static constexpr std::uintptr_t VTABLE_PRIMARY = 0x010BEA8C;
		static constexpr std::size_t    VSLOT_ONVISIBLE = 0x29; // 0x005A8D90
	};

	// =========================================================================
	// NiGeometryData, NiTriShapeData, NiTriStripsData (verified SKSE 1.7.3 + IDA)
	// =========================================================================
	class NiGeometryData
	{
	public:
		enum DirtyFlag : std::uint16_t
		{
			kDirty_Vertex       = 0x0001,
			kDirty_Normal       = 0x0002,
			kDirty_Color        = 0x0004,
			kDirty_Texture      = 0x0008,
			kDirty_Indices      = 0x0010,
			kDirty_Triangles    = 0x0020,
			kConsistency_Static = 0x4000,
			kConsistency_Mask   = 0x7000
		};

		void*         vtable;                  // +0x00
		volatile long m_refCount;              // +0x04
		std::uint16_t m_usVertices;            // +0x08
		std::uint16_t m_usID;                  // +0x0A
		std::uint16_t m_usDirtyFlags;          // +0x0C
		std::uint16_t m_usDataFlags;           // +0x0E
		NiBound       m_kBound;                // +0x10
		NiPoint3*     m_pkVertex;              // +0x20
		NiPoint3*     m_pkNormal;              // +0x24
		void*         m_pkColor;               // +0x28
		void*         m_pkTexture;             // +0x2C
		std::uint32_t unk30;                   // +0x30
		std::uint32_t unk34;                   // +0x34
		std::uint32_t unk38;                   // +0x38
		void*         m_spAdditionalGeomData;  // +0x3C
		void*         m_pkBuffData;            // +0x40
		std::uint8_t  m_ucKeepFlags;           // +0x44
		std::uint8_t  m_ucCompressFlags;       // +0x45
		std::uint8_t  hasGeoData;              // +0x46
		std::uint8_t  pad47;                   // +0x47

		void IncRef() noexcept { ::InterlockedIncrement(&m_refCount); }
		void DecRef() noexcept
		{
			if (::InterlockedDecrement(&m_refCount) == 0) {
				using DtorFn = void(__thiscall*)(NiGeometryData*);
				auto* vt = *reinterpret_cast<void***>(this);
				reinterpret_cast<DtorFn>(vt[1])(this);
			}
		}

		[[nodiscard]] const NiRTTI* GetRTTI() const noexcept
		{
			using Fn = const NiRTTI*(__thiscall*)(const NiGeometryData*);
			auto* vt = *reinterpret_cast<void* const* const*>(this);
			return reinterpret_cast<Fn>(vt[2])(this);
		}

		void MarkMutableDirty(std::uint16_t a_dirtyBits) noexcept
		{
			// Verified TESV.exe 1.9.32.0.8 @ 0x00CD7870 & 0x00CD7120:
			// Clear kConsistency_Static (0x4000) so DX9 repacks buffers.
			m_usDirtyFlags = static_cast<std::uint16_t>((m_usDirtyFlags & ~kConsistency_Mask) | a_dirtyBits);
		}
	};
	static_assert(offsetof(NiGeometryData, m_usDirtyFlags) == 0x0C);
	static_assert(offsetof(NiGeometryData, m_pkVertex) == 0x20);
	static_assert(offsetof(NiGeometryData, m_pkBuffData) == 0x40);
	static_assert(sizeof(NiGeometryData) == 0x48);

	class NiTriBasedGeomData : public NiGeometryData
	{
	public:
		std::uint16_t m_usTriangles;       // +0x48
		std::uint16_t m_usActiveTriangles; // +0x4A
	};
	static_assert(sizeof(NiTriBasedGeomData) == 0x4C);

	class NiTriShapeData : public NiTriBasedGeomData
	{
	public:
		std::uint32_t  m_uiTriListLength; // +0x4C
		std::uint16_t* m_pusTriList;      // +0x50
	};
	static_assert(offsetof(NiTriShapeData, m_pusTriList) == 0x50);
	static_assert(sizeof(NiTriShapeData) == 0x54);

	class NiTriStripsData : public NiTriBasedGeomData
	{
	public:
		std::uint16_t  m_usStrips;        // +0x4C
		std::uint16_t  pad4E;             // +0x4E
		std::uint16_t* m_pusStripLengths; // +0x50
		std::uint16_t* m_pusStripLists;   // +0x54
	};
	static_assert(offsetof(NiTriStripsData, m_pusStripLengths) == 0x50);
	static_assert(offsetof(NiTriStripsData, m_pusStripLists) == 0x54);
	static_assert(sizeof(NiTriStripsData) == 0x58);

	// =========================================================================
	// NiSkinData, NiSkinPartition, NiSkinInstance, BSDismemberSkinInstance
	// =========================================================================
	class NiSkinPartition
	{
	public:
		struct Partition
		{
			std::uint16_t* m_pusBones;         // +0x00
			float*         m_pfWeights;        // +0x04
			std::uint16_t* m_pusVertexMap;     // +0x08
			std::uint8_t*  m_pucBonePalette;   // +0x0C
			std::uint16_t* m_pusTriList;       // +0x10
			std::uint16_t* m_pusStripLengths;  // +0x14
			std::uint16_t  m_usVertices;       // +0x18
			std::uint16_t  m_usTriangles;      // +0x1A
			std::uint16_t  m_usBones;          // +0x1C
			std::uint16_t  m_usStrips;         // +0x1E
			std::uint16_t  m_usBonesPerVertex; // +0x20
			std::uint8_t   pad22[2];           // +0x22
			void*          m_pkBuffData;       // +0x24
		};
		static_assert(sizeof(Partition) == 0x28);
		static_assert(offsetof(Partition, m_pkBuffData) == 0x24);

		void*         vtable;         // +0x00
		volatile long m_refCount;     // +0x04
		std::uint32_t m_uiPartitions; // +0x08
		Partition*    m_pkPartitions; // +0x0C

		void IncRef() noexcept { ::InterlockedIncrement(&m_refCount); }
		void DecRef() noexcept
		{
			if (::InterlockedDecrement(&m_refCount) == 0) {
				using DtorFn = void(__thiscall*)(NiSkinPartition*);
				auto* vt = *reinterpret_cast<void***>(this);
				reinterpret_cast<DtorFn>(vt[1])(this);
			}
		}
	};
	static_assert(sizeof(NiSkinPartition) == 0x10);

	class NiSkinData
	{
	public:
		struct BoneVertData
		{
			std::uint16_t m_usVert; // +0x00
			std::uint8_t  pad02[2]; // +0x02
			float         m_fWeight;// +0x04
		};
		static_assert(sizeof(BoneVertData) == 0x08);

		struct BoneData
		{
			NiTransform   m_kSkinToBone;    // +0x00
			NiBound       m_kBound;         // +0x34
			BoneVertData* m_pkBoneVertData; // +0x44
			std::uint16_t m_usVerts;        // +0x48
			std::uint8_t  pad4A[2];         // +0x4A
		};
		static_assert(sizeof(BoneData) == 0x4C);

		void*            vtable;              // +0x00
		volatile long    m_refCount;          // +0x04
		NiSkinPartition* m_spSkinPartition;   // +0x08
		NiTransform      m_kRootParentToSkin; // +0x0C
		BoneData*        m_pkBoneData;        // +0x40
		std::uint32_t    m_uiBones;           // +0x44
	};
	static_assert(offsetof(NiSkinData, m_pkBoneData) == 0x40);
	static_assert(offsetof(NiSkinData, m_uiBones) == 0x44);

	class NiSkinInstance
	{
	public:
		void*            vtable;            // +0x00
		volatile long    m_refCount;        // +0x04
		NiSkinData*      m_spSkinData;      // +0x08
		NiSkinPartition* m_spSkinPartition; // +0x0C
		NiAVObject*      m_pkRootParent;    // +0x10
		NiAVObject**     m_ppkBones;        // +0x14
		NiTransform**    m_worldTransforms; // +0x18
		std::int32_t     unk1C;             // +0x1C
		std::uint32_t    m_uiBoneNodes;     // +0x20
		std::uint32_t    numFlags;          // +0x24
		std::uint32_t    unk28;             // +0x28
		std::uint32_t*   flags;             // +0x2C
		std::uint32_t    unk30;             // +0x30
		std::uint32_t    unk34;             // +0x34

		[[nodiscard]] const NiRTTI* GetRTTI() const noexcept
		{
			using Fn = const NiRTTI*(__thiscall*)(const NiSkinInstance*);
			auto* vt = *reinterpret_cast<void* const* const*>(this);
			return reinterpret_cast<Fn>(vt[2])(this);
		}

		[[nodiscard]] NiSkinInstance* Copy() noexcept
		{
			using Fn = NiSkinInstance*(__thiscall*)(NiSkinInstance*);
			return reinterpret_cast<Fn>(0x00AAFF30)(this);
		}
	};
	static_assert(sizeof(NiSkinInstance) == 0x38);

	// Verified TESV.exe 1.9.32.0.8 @ 0x00ABD7F0, 0x00ABD670, 0x0046AA60
	class BSDismemberSkinInstance : public NiSkinInstance
	{
	public:
		struct PartitionInfo
		{
			std::uint8_t  visible;         // +0x00 (editorVisible)
			std::uint8_t  startNetBoneSet; // +0x01
			std::uint16_t slot;            // +0x02 (bodyPart slot ID)
		};
		static_assert(sizeof(PartitionInfo) == 0x04);

		std::uint32_t  numPartitions; // +0x38
		PartitionInfo* partitions;    // +0x3C
		bool           unk40;         // +0x40 (logical OR of partition visibility)
		std::uint8_t   pad41[3];      // +0x41

		void UpdateDismemberPartion(std::uint16_t a_slot, bool a_enable) noexcept
		{
			using Fn = void(__thiscall*)(BSDismemberSkinInstance*, std::uint16_t, bool);
			reinterpret_cast<Fn>(0x0046AA60)(this, a_slot, a_enable);
		}
	};
	static_assert(offsetof(BSDismemberSkinInstance, numPartitions) == 0x38);
	static_assert(offsetof(BSDismemberSkinInstance, partitions) == 0x3C);
	static_assert(offsetof(BSDismemberSkinInstance, unk40) == 0x40);
	static_assert(sizeof(BSDismemberSkinInstance) == 0x44);

	inline BSDismemberSkinInstance* AsBSDismemberSkinInstance(NiSkinInstance* a_skin) noexcept
	{
		if (!a_skin) {
			return nullptr;
		}
		if (IsNiKindOf(a_skin->GetRTTI(), reinterpret_cast<const NiRTTI*>(NiRTTIAddr::BSDismemberSkinInstance))) {
			return static_cast<BSDismemberSkinInstance*>(a_skin);
		}
		return nullptr;
	}

	class NiGeometry : public NiAVObject
	{
	public:
		void*           m_spPropertyState; // +0xA8
		void*           m_spEffectState;   // +0xAC
		NiGeometryData* m_spModelData;     // +0xB0
		NiSkinInstance* m_spSkinInstance;  // +0xB4

		void SetModelData(NiGeometryData* a_data) noexcept
		{
			using Fn = void(__thiscall*)(NiGeometry*, NiGeometryData*);
			auto* vt = *reinterpret_cast<void***>(this);
			reinterpret_cast<Fn>(vt[0x37])(this, a_data);
		}
	};
	static_assert(offsetof(NiGeometry, m_spModelData) == 0xB0);
	static_assert(offsetof(NiGeometry, m_spSkinInstance) == 0xB4);
	static_assert(sizeof(NiGeometry) == 0xB8);

	class NiTriBasedGeom : public NiGeometry
	{};

	class NiTriShape : public NiTriBasedGeom
	{};

	class NiTriStrips : public NiTriBasedGeom
	{};

	// =========================================================================
	// BGSHeadPart, BipedObject, BipedAnim, ARMA/NPC/Actor Helpers (verified LE)
	// =========================================================================
	class BGSHeadPart : public TESForm
	{
	public:
		enum HeadPartType : std::uint32_t
		{
			kMisc = 0,
			kFace = 1,
			kEyes = 2,
			kHair = 3,
			kFacialHair = 4,
			kScar = 5,
			kBrows = 6
		};

		std::uint8_t           pad14[0x24]; // +0x14..+0x37
		std::uint8_t           partFlags;   // +0x38
		std::uint8_t           pad39[3];    // +0x39
		std::uint32_t          type;        // +0x3C
		BSTArray<BGSHeadPart*> extraParts;  // +0x40
		std::uint8_t           pad4C[0x48]; // +0x4C..+0x93
		BSFixedString          partName;    // +0x94
	};
	static_assert(offsetof(BGSHeadPart, type) == 0x3C);
	static_assert(offsetof(BGSHeadPart, extraParts) == 0x40);
	static_assert(offsetof(BGSHeadPart, partName) == 0x94);

	struct BipedObject
	{
		TESForm*           item;       // +0x00
		TESObjectARMA*     addon;      // +0x04
		void*              model;      // +0x08
		void*              textureSet; // +0x0C
		NiRefPtr<NiNode>   partClone;  // +0x10
		void*              unk14;      // +0x14
		std::uint8_t       unk18;      // +0x18
		std::uint8_t       pad19[3];   // +0x19
		void*              unk1C;      // +0x1C
	};
	static_assert(sizeof(BipedObject) == 0x20);

	class BipedAnim
	{
	public:
		static constexpr std::uint32_t kEditorTotal = 0x2A; // 42 biped object slots

		volatile long   refCount;                    // +0x00
		NiNode*         root;                        // +0x04
		BipedObject     objects[kEditorTotal];       // +0x08
		BipedObject     bufferedObjects[kEditorTotal];// +0x548
		ObjectRefHandle actorRef;                    // +0xA88

		void IncRef() noexcept { ::InterlockedIncrement(&refCount); }
		void DecRef() noexcept { ::InterlockedDecrement(&refCount); }
	};
	static_assert(offsetof(BipedAnim, objects) == 0x08);
	static_assert(offsetof(BipedAnim, actorRef) == 0xA88);

	// Verified TESObjectARMA offsets (SKSE 1.7.3 GameObjects.h):
	// +0x1C: BGSBipedObjectForm biped (slotMask at +0x20)
	// +0x34: TESModelTextureSwap models[2][2] (stride 0x1C; BSFixedString model at +0x04)
	inline std::uint32_t GetARMASlotMask(const TESObjectARMA* a_arma) noexcept
	{
		if (!a_arma) return 0u;
		return *reinterpret_cast<const std::uint32_t*>(reinterpret_cast<std::uintptr_t>(a_arma) + 0x20);
	}

	inline const char* GetARMABipedModelPath(const TESObjectARMA* a_arma, bool a_female) noexcept
	{
		if (!a_arma) return nullptr;
		const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(a_arma) + 0x34 + (a_female ? 0x1Cu : 0x0u) + 0x04;
		return *reinterpret_cast<const char* const*>(base);
	}

	// Verified TESNPC headpart/overlay offsets & functions (SKSE 1.7.3 GameObjects.h/.cpp + GameData.cpp)
	inline BGSHeadPart** GetNPCHeadParts(const TESNPC* a_npc, std::uint8_t& a_outCount) noexcept
	{
		if (!a_npc) {
			a_outCount = 0;
			return nullptr;
		}
		const auto base = reinterpret_cast<std::uintptr_t>(a_npc);
		a_outCount = *reinterpret_cast<const std::uint8_t*>(base + 0x150);
		return *reinterpret_cast<BGSHeadPart* const*>(base + 0x14C) ? *reinterpret_cast<BGSHeadPart***>(base + 0x14C) : nullptr;
	}

	inline bool NPCHasOverlays(TESNPC* a_npc) noexcept
	{
		if (!a_npc) return false;
		using Fn = bool(__thiscall*)(TESNPC*);
		return reinterpret_cast<Fn>(0x005681C0)(a_npc);
	}

	inline BGSHeadPart** NPCGetBaseOverlays(TESNPC* a_npc) noexcept
	{
		if (!a_npc) return nullptr;
		using Fn = BGSHeadPart**(__cdecl*)(TESNPC*);
		return reinterpret_cast<Fn>(0x00568280)(a_npc);
	}

	inline std::uint32_t NPCGetNumBaseOverlays(TESNPC* a_npc) noexcept
	{
		if (!a_npc) return 0u;
		using Fn = std::uint32_t(__cdecl*)(TESNPC*);
		return reinterpret_cast<Fn>(0x005682F0)(a_npc);
	}

	// Verified Actor vtable & member helpers (TESV.exe 1.9.32.0.8)
	inline NiAVObject* ActorGet3D(const Actor* a_actor, bool a_firstPerson = false) noexcept
	{
		if (!a_actor) return nullptr;
		auto* vt = *reinterpret_cast<void* const* const*>(a_actor);
		using Fn = NiAVObject*(__thiscall*)(const Actor*, bool);
		return reinterpret_cast<Fn>(vt[0x6F])(a_actor, a_firstPerson);
	}

	inline BSFaceGenNiNode* ActorGetFaceNodeSkinned(Actor* a_actor) noexcept
	{
		if (!a_actor) return nullptr;
		auto* vt = *reinterpret_cast<void* const* const*>(a_actor);
		using Fn = BSFaceGenNiNode*(__thiscall*)(Actor*);
		return reinterpret_cast<Fn>(vt[0x61])(a_actor);
	}

	inline BipedAnim* ActorGetCurrentBiped(const Actor* a_actor) noexcept
	{
		if (!a_actor) return nullptr;
		return *reinterpret_cast<BipedAnim* const*>(reinterpret_cast<std::uintptr_t>(a_actor) + 0x188);
	}

	// Verified TESV.exe 1.9.32.0.8: PlayerCharacter[0x7E] (0x007332F0) and Character[0x7E] (0x004E69F0)
	// return BSTSmartPointer<BipedAnim>& (i.e. BipedAnim**), NOT BipedAnim*.
	inline BipedAnim* ActorGetBiped(const Actor* a_actor, bool a_firstPerson = false) noexcept
	{
		if (!a_actor) return nullptr;
		auto* vt = *reinterpret_cast<void* const* const*>(a_actor);
		using Fn = BipedAnim**(__thiscall*)(const Actor*, bool);
		if (auto** bp = reinterpret_cast<Fn>(vt[0x7E])(a_actor, a_firstPerson); bp && *bp) {
			return *bp;
		}
		return ActorGetCurrentBiped(a_actor);
	}

	// Verified TESV.exe 1.9.32.0.8:
	//   0x00476800 (__cdecl):   InventoryChanges* GetInventoryChanges(const TESObjectREFR*)
	//   0x0040C400 (__thiscall): bool ExtraDataList::IsWorn(bool a_either, bool a_left)
	//   0x00401A50 (TESObjectARMO[0x19]): IsPlayable() -> (formFlags & 0x00000004) == 0
	inline bool IsActorSkinOrNonPlayableArmor(const Actor* a_actor, const TESObjectARMO* a_armor) noexcept
	{
		if (!a_armor) {
			return true;
		}
		if ((a_armor->formFlags & 0x00000004u) != 0) {
			return true;
		}
		if (a_actor) {
			if (const auto* race = a_actor->GetRace(); race && race->skinForm.skin == a_armor) {
				return true;
			}
			if (const auto* npc = a_actor->GetActorBase()) {
				if (npc->skinForm.skin == a_armor || npc->farSkin == a_armor) {
					return true;
				}
			}
		}
		return false;
	}

	inline TESObjectARMO* ActorGetWornArmorBySlotIndex(const Actor* a_actor, std::uint32_t a_bipedObjIndex) noexcept
	{
		if (!a_actor || a_bipedObjIndex >= BipedAnim::kEditorTotal) {
			return nullptr;
		}

		const std::uint32_t slotMask = (a_bipedObjIndex < 32u) ? (1u << a_bipedObjIndex) : 0u;

		// Primary path: query InventoryChanges worn items (matches SE Actor::GetWornArmor; excludes Race/NPC skins)
		if (slotMask != 0u) {
			using GetInvChangesFn = void*(__cdecl*)(const Actor*);
			using IsWornFn = bool(__thiscall*)(const void*, bool, bool);
			if (const auto* invChanges = reinterpret_cast<GetInvChangesFn>(0x00476800)(a_actor)) {
				struct SimpleListNode
				{
					void*           item;
					SimpleListNode* next;
				};
				struct InvEntryData
				{
					TESForm*        object;
					SimpleListNode* extraLists;
					std::int32_t    countDelta;
				};

				const auto* entryNode = *reinterpret_cast<SimpleListNode* const*>(invChanges);
				for (; entryNode != nullptr; entryNode = entryNode->next) {
					const auto* entry = static_cast<const InvEntryData*>(entryNode->item);
					if (!entry || !entry->object || !entry->object->Is(FormType::Armor)) {
						continue;
					}
					auto* armor = static_cast<TESObjectARMO*>(entry->object);
					if ((static_cast<std::uint32_t>(armor->bipedModel.bipedObjectSlots) & slotMask) == 0u) {
						continue;
					}
					if (IsActorSkinOrNonPlayableArmor(a_actor, armor)) {
						continue;
					}
					for (const auto* xlNode = entry->extraLists; xlNode != nullptr; xlNode = xlNode->next) {
						if (xlNode->item && reinterpret_cast<IsWornFn>(0x0040C400)(xlNode->item, true, false)) {
							return armor;
						}
					}
				}
				return nullptr;
			}
		}

		// Fallback when InventoryChanges is absent: inspect BipedAnim while excluding Race/NPC skins & non-playable armors
		if (auto* biped = ActorGetBiped(a_actor, false)) {
			if (auto* item = biped->objects[a_bipedObjIndex].item) {
				if (item->Is(FormType::Armor)) {
					auto* armor = static_cast<TESObjectARMO*>(item);
					if (!IsActorSkinOrNonPlayableArmor(a_actor, armor)) {
						return armor;
					}
				}
			}
		}
		return nullptr;
	}

	inline void ActorQueueNiNodeUpdate(Actor* a_actor, bool a_updateWeight = false) noexcept
	{
		if (!a_actor) return;
		using Fn = void(__thiscall*)(Actor*, bool);
		reinterpret_cast<Fn>(0x00730EE0)(a_actor, a_updateWeight);
	}

	// =========================================================================
	// Scene-graph traversal helper (replaces RE::BSVisit::TraverseScenegraphGeometries)
	// =========================================================================
	template <class Fn>
	void TraverseScenegraphGeometries(NiAVObject* a_obj, Fn&& a_fn, int a_depth = 0)
	{
		if (!a_obj || a_depth > 16) {
			return;
		}
		if (auto* geom = AsTriBasedGeom(a_obj)) {
			a_fn(geom);
		}
		if (auto* node = AsNiNode(a_obj)) {
			if (node->m_children.m_data && node->m_children.m_arrayBufLen > 0) {
				const std::uint16_t count = node->m_children.m_arrayBufLen;
				for (std::uint16_t i = 0; i < count; ++i) {
					if (auto* child = node->m_children.m_data[i]) {
						TraverseScenegraphGeometries(child, a_fn, a_depth + 1);
					}
				}
			}
		}
	}


	// =========================================================================
	// Minimal Binary-Exact SKSE 1.7.3 Papyrus VM Registration (StaticFunctionTag)
	// Verified against refs/skse_1_07_03/src/skse/skse/PapyrusNativeFunctions.h
	// =========================================================================
	struct StaticFunctionTag {};

	namespace BSScript
	{
		using VMTypeID = std::uint32_t;
		using VMStackID = std::uint32_t;

		struct TypeInfo
		{
			enum RawType : std::uint32_t
			{
				kNone = 0,
				kBool = 5
			};
			VMTypeID type{ kNone };
		};

		struct Variable
		{
			VMTypeID type{ 0 };
			union
			{
				std::int32_t i;
				float        f;
				bool         b;
				void*        p;
			} data{};
		};
		static_assert(sizeof(Variable) == 0x08);

		struct StackFrame;
		struct Stack
		{
			std::uint32_t GetOffset(StackFrame* a_frame) noexcept
			{
				using Fn = std::uint32_t(__thiscall*)(Stack*, StackFrame*);
				return reinterpret_cast<Fn>(0x00C3A620)(this, a_frame);
			}
			Variable* Get(StackFrame* a_frame, std::uint32_t a_idx, std::uint32_t a_offset) noexcept
			{
				using Fn = Variable*(__thiscall*)(Stack*, StackFrame*, std::uint32_t, std::uint32_t);
				return reinterpret_cast<Fn>(0x00C3AC40)(this, a_frame, a_idx, a_offset);
			}
		};

		struct StackFrame
		{
			Stack*        stack;
			std::uint32_t unk04[5];
			std::uint32_t stackID;
		};

		class IVirtualMachine;

		struct IFunction
		{
			virtual ~IFunction() = default;                                                                                        // 00
			virtual const BSFixedString& GetName() const = 0;                                                                      // 01
			virtual const BSFixedString& GetScriptName() const = 0;                                                                // 02
			virtual const BSFixedString& GetStateName() const = 0;                                                                 // 03
			virtual void GetReturnType(TypeInfo& a_dst) const = 0;                                                                 // 04
			virtual std::uint32_t GetNumParams() const = 0;                                                                        // 05
			virtual TypeInfo& GetParam(std::uint32_t a_idx, BSFixedString& a_nameOut, TypeInfo& a_typeOut) const = 0;              // 06
			virtual std::uint32_t GetNumParams2() const = 0;                                                                       // 07
			virtual bool IsNative() const = 0;                                                                                     // 08
			virtual bool IsStatic() const = 0;                                                                                     // 09
			virtual bool IsEvent() const = 0;                                                                                      // 0A
			virtual std::uint32_t Unk_0B() = 0;                                                                                    // 0B
			virtual std::uint32_t GetUnk24() const = 0;                                                                            // 0C
			virtual const BSFixedString& GetStr28() const = 0;                                                                     // 0D
			virtual void Unk_0E(std::uint32_t) = 0;                                                                                // 0E
			virtual std::uint32_t Invoke(void* a_stackPtr, std::uint32_t a_unk1, IVirtualMachine* a_vm, std::uint32_t a_unk3) = 0; // 0F
			virtual const BSFixedString& GetSource() const = 0;                                                                    // 10
			virtual bool Unk_11(std::uint32_t, std::uint32_t*) = 0;                                                                // 11
			virtual bool GetParamName(std::uint32_t a_idx, BSFixedString& a_out) const = 0;                                        // 12
			virtual bool GetUnk21() const = 0;                                                                                     // 13
			virtual void SetUnk21(bool a_arg) = 0;                                                                                 // 14

			volatile long refCount{ 0 };
		};
		static_assert(sizeof(IFunction) == 0x08);

		class NativeFunctionBase : public IFunction
		{
		public:
			struct ParamInfo
			{
				struct Entry
				{
					BSFixedString name;
					VMTypeID      type;
				};
				Entry*        data{ nullptr };
				std::uint16_t numParams{ 0 };
				std::uint16_t realNumParams{ 0 };
			};

			NativeFunctionBase(const char* a_fnName, const char* a_className, bool a_isStatic, std::uint32_t a_numParams) noexcept
			{
				using Fn = NativeFunctionBase*(__thiscall*)(NativeFunctionBase*, const char*, const char*, std::uint32_t, std::uint32_t);
				reinterpret_cast<Fn>(0x00C46C00)(this, a_fnName, a_className, a_isStatic ? 1u : 0u, a_numParams);
			}
			~NativeFunctionBase() override
			{
				using Fn = void(__thiscall*)(NativeFunctionBase*);
				reinterpret_cast<Fn>(0x00C46AD0)(this);
			}

			const BSFixedString& GetName() const override { return m_fnName; }
			const BSFixedString& GetScriptName() const override { return m_scriptName; }
			const BSFixedString& GetStateName() const override { return m_stateName; }
			void GetReturnType(TypeInfo& a_dst) const override { a_dst.type = m_retnType; }
			std::uint32_t GetNumParams() const override { return m_params.realNumParams; }
			TypeInfo& GetParam(std::uint32_t a_idx, BSFixedString& a_nameOut, TypeInfo& a_typeOut) const override
			{
				using Fn = TypeInfo&(__thiscall*)(const NativeFunctionBase*, std::uint32_t, BSFixedString&, TypeInfo&);
				return reinterpret_cast<Fn>(0x00C46F50)(this, a_idx, a_nameOut, a_typeOut);
			}
			std::uint32_t GetNumParams2() const override { return m_params.realNumParams; }
			bool IsNative() const override { return true; }
			bool IsStatic() const override { return m_isStatic; }
			bool IsEvent() const override { return false; }
			std::uint32_t Unk_0B() override { return 0; }
			std::uint32_t GetUnk24() const override { return m_flags; }
			const BSFixedString& GetStr28() const override { return m_unk28; }
			void Unk_0E(std::uint32_t) override {}
			std::uint32_t Invoke(void* a_stackPtr, std::uint32_t a_unk1, IVirtualMachine* a_vm, std::uint32_t a_unk3) override
			{
				using Fn = std::uint32_t(__thiscall*)(NativeFunctionBase*, void*, std::uint32_t, IVirtualMachine*, std::uint32_t);
				return reinterpret_cast<Fn>(0x00C46CB0)(this, a_stackPtr, a_unk1, a_vm, a_unk3);
			}
			const BSFixedString& GetSource() const override
			{
				using Fn = const BSFixedString&(__thiscall*)(const NativeFunctionBase*);
				return reinterpret_cast<Fn>(0x00C46B10)(this);
			}
			bool Unk_11(std::uint32_t, std::uint32_t* a_out) override
			{
				if (a_out) *a_out = 0;
				return false;
			}
			bool GetParamName(std::uint32_t a_idx, BSFixedString& a_out) const override
			{
				using Fn = bool(__thiscall*)(const NativeFunctionBase*, std::uint32_t, BSFixedString&);
				return reinterpret_cast<Fn>(0x00C46F60)(this, a_idx, a_out);
			}
			bool GetUnk21() const override { return m_isCallableFromTasklet; }
			void SetUnk21(bool a_arg) override { m_isCallableFromTasklet = a_arg; }

			virtual bool HasCallback() const = 0;
			virtual bool Run(Variable* a_baseValue, IVirtualMachine* a_vm, VMStackID a_stackID, Variable* a_resultValue, StackFrame* a_frame) = 0;

			static void* operator new(std::size_t a_sz) { return FormHeap_Allocate(a_sz); }
			static void  operator delete(void* a_ptr) { FormHeap_Free(a_ptr); }

		protected:
			BSFixedString m_fnName;
			BSFixedString m_scriptName;
			BSFixedString m_stateName;
			VMTypeID      m_retnType{ 0 };
			ParamInfo     m_params;
			bool          m_isStatic{ false };
			bool          m_isCallableFromTasklet{ false };
			bool          m_isLatent{ false };
			std::uint8_t  m_pad23{ 0 };
			std::uint32_t m_flags{ 0 };
			BSFixedString m_unk28;
		};
		static_assert(sizeof(NativeFunctionBase) == 0x2C);

		class NativeFunction0Bool final : public NativeFunctionBase
		{
		public:
			using CallbackT = bool (*)(StaticFunctionTag*);
			NativeFunction0Bool(const char* a_fnName, const char* a_className, CallbackT a_cb) noexcept
				: NativeFunctionBase(a_fnName, a_className, true, 0), _cb(a_cb)
			{
				m_retnType = TypeInfo::kBool;
			}
			bool HasCallback() const override { return _cb != nullptr; }
			bool Run(Variable*, IVirtualMachine*, VMStackID, Variable* a_res, StackFrame*) override
			{
				if (!_cb) return false;
				const bool r = _cb(nullptr);
				if (a_res) {
					a_res->type = TypeInfo::kBool;
					a_res->data.b = r;
				}
				return true;
			}
		private:
			CallbackT _cb{ nullptr };
		};

		class NativeFunction1VoidBool final : public NativeFunctionBase
		{
		public:
			using CallbackT = void (*)(StaticFunctionTag*, bool);
			NativeFunction1VoidBool(const char* a_fnName, const char* a_className, CallbackT a_cb) noexcept
				: NativeFunctionBase(a_fnName, a_className, true, 1), _cb(a_cb)
			{
				m_retnType = TypeInfo::kNone;
				if (m_params.data) {
					m_params.data[0].type = TypeInfo::kBool;
				}
			}
			bool HasCallback() const override { return _cb != nullptr; }
			bool Run(Variable*, IVirtualMachine*, VMStackID, Variable* a_res, StackFrame* a_frame) override
			{
				if (!_cb || !a_frame || !a_frame->stack) return false;
				const std::uint32_t offset = a_frame->stack->GetOffset(a_frame);
				const Variable*     arg0 = a_frame->stack->Get(a_frame, 0, offset);
				_cb(nullptr, arg0 ? arg0->data.b : false);
				if (a_res) {
					a_res->type = TypeInfo::kNone;
					a_res->data.i = 0;
				}
				return true;
			}
		private:
			CallbackT _cb{ nullptr };
		};

		class IVirtualMachine
		{
		public:
			static constexpr std::uint32_t kFunctionFlag_NoWait = 0x01;

			void RegisterFunctionRaw(IFunction* a_fn) noexcept
			{
				auto* vt = *reinterpret_cast<void* const* const*>(this);
				using Fn = void(__thiscall*)(IVirtualMachine*, IFunction*);
				reinterpret_cast<Fn>(vt[0x17])(this, a_fn);
			}

			void SetFunctionFlags(const char* a_className, const char* a_fnName, std::uint32_t a_flags) noexcept
			{
				auto* vt = *reinterpret_cast<void* const* const*>(this);
				using Fn = void(__thiscall*)(IVirtualMachine*, const char*, const char*, std::uint32_t);
				reinterpret_cast<Fn>(vt[0x19])(this, a_className, a_fnName, a_flags);
			}

			void RegisterStaticBoolGetter(const char* a_fnName, const char* a_className, NativeFunction0Bool::CallbackT a_cb)
			{
				RegisterFunctionRaw(new NativeFunction0Bool(a_fnName, a_className, a_cb));
				SetFunctionFlags(a_className, a_fnName, kFunctionFlag_NoWait);
			}

			void RegisterStaticBoolSetter(const char* a_fnName, const char* a_className, NativeFunction1VoidBool::CallbackT a_cb)
			{
				RegisterFunctionRaw(new NativeFunction1VoidBool(a_fnName, a_className, a_cb));
				SetFunctionFlags(a_className, a_fnName, kFunctionFlag_NoWait);
			}
		};
	}
}

// =============================================================================
// SKSE 1.7.3 Papyrus & NiNodeUpdateEvent Extensions
// =============================================================================
// SKSEPapyrusInterface is provided by RE_LE_Compat's SKSE_LE.h (binary-exact
// SKSE 1.7.3 PluginAPI.h). Its Register callback receives a VMClassRegistry*;
// main.cpp adapts it to RE::BSScript::IVirtualMachine (same registry object).

namespace SKSE
{
	struct NiNodeUpdateEvent
	{
		RE::TESObjectREFR* reference;
	};
	static_assert(sizeof(NiNodeUpdateEvent) == 0x04);

	inline RE::BSTEventSource<NiNodeUpdateEvent>* GetNiNodeUpdateEventSource() noexcept
	{
		auto* m = GetMessagingInterface();
		if (!m || !m->GetEventDispatcher) {
			return nullptr;
		}
		return static_cast<RE::BSTEventSource<NiNodeUpdateEvent>*>(
			m->GetEventDispatcher(SKSEMessagingInterface::kDispatcher_NiNodeUpdateEvent));
	}
}

// =============================================================================
// Deferred po3_Tweaks (LE) EditorID Integration
// CRITICAL: DynamicHelmetHair.dll loads alphabetically BEFORE po3_Tweaks.dll.
// Never probe GetModuleHandleA("po3_Tweaks.dll") during SKSEPlugin_Load;
// call ResolvePo3TweaksDeferred() on kMessage_PostLoad / kMessage_DataLoaded.
// =============================================================================
namespace DynamicHelmetHair::Po3Tweaks
{
	using GetFormEditorIDFn = const char*(__cdecl*)(std::uint32_t);

	inline std::atomic<GetFormEditorIDFn> g_getFormEditorID{ nullptr };
	inline std::atomic<bool>              g_checked{ false };

	inline bool ResolveDeferred() noexcept
	{
		if (g_getFormEditorID.load(std::memory_order_acquire) != nullptr) {
			return true;
		}
		const HMODULE mod = ::GetModuleHandleA("po3_Tweaks.dll");
		if (mod) {
			auto fn = reinterpret_cast<GetFormEditorIDFn>(::GetProcAddress(mod, "GetFormEditorID"));
			g_getFormEditorID.store(fn, std::memory_order_release);
		}
		g_checked.store(true, std::memory_order_release);
		return g_getFormEditorID.load(std::memory_order_acquire) != nullptr;
	}

	[[nodiscard]] inline bool IsAvailable() noexcept
	{
		return g_getFormEditorID.load(std::memory_order_acquire) != nullptr;
	}

	[[nodiscard]] inline const char* GetFormEditorID(std::uint32_t a_formID) noexcept
	{
		if (const auto fn = g_getFormEditorID.load(std::memory_order_acquire)) {
			return fn(a_formID);
		}
		return nullptr;
	}
}
