// FirstPersonHeadShadow — keeps the player's head in the shadow while it is invisible in first person.
// Copyright (C) 2026 Stani83. GPL-3.0-or-later (see LICENSE).
//
// Improved Camera SE hides the head by scaling the head bone, which removes it from the shadow maps too. Here the head
// keeps its size (bEnableHead=1) and its shapes are skipped only in the main view: BSShaderProperty::GetRenderPasses
// (vfunc 0x2A) returns no passes for them. Shadow maps are built by GetRenderPasses_ShadowMapOrMask (0x2B), which is
// only counted (diagnostics), never changed.
//
// Threads: the shape list is rebuilt on the main thread (SKSE task). The hooks run on culling job threads and only read
// a published table. Replaced tables and records are kept for a few seconds before they are freed.

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace
{
	using Clock = std::chrono::steady_clock;

	constexpr auto          kIni = L"Data\\SKSE\\Plugins\\FirstPersonHeadShadow.ini";
	constexpr std::uint32_t kModeWaterReflection = 0x15;
	constexpr std::size_t   kTableSize = 2048;   // power of two
	constexpr std::size_t   kMaxShapes = 1024;
	constexpr int           kMaxReports = 60;

	std::atomic<bool>  g_enable{ true };
	std::atomic<bool>  g_hideDepth{ false };
	std::atomic<bool>  g_hideReflection{ false };
	std::atomic<bool>  g_raceMenu{ false };   // the character editor is open: the head must stay visible
	std::atomic<float> g_distance2{ 30.0f * 30.0f };
	bool               g_log = true;
	bool               g_fullLog = false;
	bool               g_fixAddons = true;
	bool               g_fixAddonsFirst = true;

	struct Record
	{
		RE::NiPointer<RE::BSGeometry> geom;
		const void*                   skin = nullptr;
		const void*                   parent = nullptr;
		bool                          head = false;
		std::string                   why;
		std::uint32_t                 seen = 0;
		// diagnostics
		std::atomic<std::uint32_t> mainCalls{ 0 }, otherCalls{ 0 }, hidden{ 0 }, shadowCalls{ 0 }, shadowPasses{ 0 }, depthCalls{ 0 };
		std::atomic<std::uint32_t> winMain{ 0 }, winShadow{ 0 }, winOk{ 0 }, lastPass{ 0 };
	};

	struct Slot
	{
		const RE::BSGeometry* key = nullptr;
		Record*               rec = nullptr;
	};

	struct Table
	{
		std::array<Slot, kTableSize>  slots{};
		RE::NiPointer<RE::NiAVObject> headNode;
	};

	std::atomic<const Table*> g_table{ nullptr };

	// main thread only
	std::unordered_map<const RE::BSGeometry*, std::unique_ptr<Record>> g_records;
	std::unique_ptr<Table>                                            g_tableOwner;
	std::vector<std::pair<Clock::time_point, std::unique_ptr<Record>>> g_oldRecords;
	std::vector<std::pair<Clock::time_point, std::unique_ptr<Table>>>  g_oldTables;
	std::uint32_t                                                     g_generation = 0;

	std::atomic<std::uint32_t> g_lastRealState{ RE::CameraStates::kThirdPerson };   // last camera state that is not "tween"

	std::size_t Hash(const void* a_ptr)
	{
		return static_cast<std::size_t>(((reinterpret_cast<std::uintptr_t>(a_ptr) >> 4) * 0x9E3779B97F4A7C15ull) >> 40) & (kTableSize - 1);
	}

	Record* Find(const Table* a_table, const RE::BSGeometry* a_geom)
	{
		for (std::size_t i = Hash(a_geom);; i = (i + 1) & (kTableSize - 1)) {
			const auto& s = a_table->slots[i];
			if (!s.key) return nullptr;
			if (s.key == a_geom) return s.rec;
		}
	}

	bool CameraInHead(const Table* a_table)
	{
		const auto* camera = RE::PlayerCamera::GetSingleton();
		if (!camera) return false;
		const auto* state = camera->currentState.get();
		if (!state) return false;
		std::uint32_t id = static_cast<std::uint32_t>(state->id);
		if (id == RE::CameraStates::kTween) id = g_lastRealState.load(std::memory_order_relaxed);
		if (id == RE::CameraStates::kFirstPerson) return true;
		const auto* root = camera->cameraRoot.get();
		const auto* head = a_table->headNode.get();
		if (!root || !head) return false;
		const float dx = root->world.translate.x - head->world.translate.x;
		const float dy = root->world.translate.y - head->world.translate.y;
		const float dz = root->world.translate.z - head->world.translate.z;
		return dx * dx + dy * dy + dz * dz < g_distance2.load(std::memory_order_relaxed);
	}

	// ---- hooks (render/culling threads) ------------------------------------------------------------------------------

	using PassArray = RE::BSShaderProperty::RenderPassArray;
	using GetPasses_t = PassArray* (*)(RE::BSShaderProperty*, RE::BSGeometry*, std::uint32_t, RE::BSShaderAccumulator*);
	using GetDepth_t = RE::BSRenderPass* (*)(RE::BSShaderProperty*, RE::BSGeometry*);

	bool ShouldHide(const Table* a_table, const Record* a_rec, std::uint32_t a_mode)
	{
		if (!a_rec->head || !g_enable.load(std::memory_order_relaxed)) return false;
		if (g_raceMenu.load(std::memory_order_relaxed)) return false;
		if (a_mode == kModeWaterReflection && !g_hideReflection.load(std::memory_order_relaxed)) return false;
		return CameraInHead(a_table);
	}

	template <int N>
	struct MainPasses
	{
		static inline GetPasses_t func = nullptr;

		static PassArray* thunk(RE::BSShaderProperty* a_this, RE::BSGeometry* a_geom, std::uint32_t a_mode, RE::BSShaderAccumulator* a_acc)
		{
			if (const auto* table = g_table.load(std::memory_order_acquire)) {
				if (auto* rec = Find(table, a_geom)) {
					(a_mode == 0 ? rec->mainCalls : rec->otherCalls).fetch_add(1, std::memory_order_relaxed);
					rec->winMain.fetch_add(1, std::memory_order_relaxed);
					if (ShouldHide(table, rec, a_mode)) {
						rec->hidden.fetch_add(1, std::memory_order_relaxed);
						return nullptr;
					}
				}
			}
			return func(a_this, a_geom, a_mode, a_acc);
		}
	};

	struct ShadowPasses   // never changes the result
	{
		static inline GetPasses_t func = nullptr;

		static PassArray* thunk(RE::BSShaderProperty* a_this, RE::BSGeometry* a_geom, std::uint32_t a_mode, RE::BSShaderAccumulator* a_acc)
		{
			auto* result = func(a_this, a_geom, a_mode, a_acc);
			if (const auto* table = g_table.load(std::memory_order_acquire)) {
				if (auto* rec = Find(table, a_geom)) {
					rec->shadowCalls.fetch_add(1, std::memory_order_relaxed);
					rec->winShadow.fetch_add(1, std::memory_order_relaxed);
					if (result && result->head) {
						rec->shadowPasses.fetch_add(1, std::memory_order_relaxed);
						rec->winOk.fetch_add(1, std::memory_order_relaxed);
						rec->lastPass.store(result->head->passEnum, std::memory_order_relaxed);
					}
				}
			}
			return result;
		}
	};

	struct DepthPass
	{
		static inline GetDepth_t func = nullptr;

		static RE::BSRenderPass* thunk(RE::BSShaderProperty* a_this, RE::BSGeometry* a_geom)
		{
			if (const auto* table = g_table.load(std::memory_order_acquire)) {
				if (auto* rec = Find(table, a_geom)) {
					rec->depthCalls.fetch_add(1, std::memory_order_relaxed);
					if (g_hideDepth.load(std::memory_order_relaxed) && ShouldHide(table, rec, 0)) return nullptr;
				}
			}
			return func(a_this, a_geom);
		}
	};

	template <class T, class F>
	void HookVfunc(std::uintptr_t a_vtbl, std::size_t a_index, F a_thunk)
	{
		REL::Relocation<std::uintptr_t> vtbl{ a_vtbl };
		const std::uintptr_t old = vtbl.write_vfunc(a_index, reinterpret_cast<std::uintptr_t>(a_thunk));
		T::func = reinterpret_cast<decltype(T::func)>(old);
	}

	void InstallHooks()
	{
		const std::uintptr_t lighting = REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSLightingShaderProperty[0] }.address();
		const std::uintptr_t effect = REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSEffectShaderProperty[0] }.address();
		HookVfunc<MainPasses<0>>(lighting, 0x2A, &MainPasses<0>::thunk);
		HookVfunc<ShadowPasses>(lighting, 0x2B, &ShadowPasses::thunk);
		HookVfunc<DepthPass>(lighting, 0x2F, &DepthPass::thunk);
		HookVfunc<MainPasses<1>>(effect, 0x2A, &MainPasses<1>::thunk);
		SKSE::log::info("hooks installed");
	}

	// ---- shape list (main thread) ------------------------------------------------------------------------------------

	std::string_view Name(const RE::NiAVObject* a_obj)
	{
		const char* s = a_obj ? a_obj->name.c_str() : nullptr;
		return s ? std::string_view(s) : std::string_view();
	}

	bool IsUnder(const RE::NiAVObject* a_obj, const RE::NiAVObject* a_root)
	{
		int guard = 0;
		for (const RE::NiAVObject* o = a_obj; o && guard < 128; o = o->parent, ++guard)
			if (o == a_root) return true;
		return false;
	}

	bool IsHeadSlot(std::uint16_t a_slot)
	{
		switch (a_slot) {
		case 30: case 31: case 41: case 42: case 43: case 44: case 55:
		case 130: case 131: case 141: case 142: case 143: case 230:
			return true;
		default:
			return false;
		}
	}

	// share of the skin weight (0..1) that belongs to the head bone and bones below it; -1 = the mesh has no weight list
	float HeadWeight(RE::NiSkinInstance* a_skin, const RE::NiAVObject* a_head)
	{
		auto* data = a_skin->skinData.get();
		if (!data || !a_skin->bones) return -1.0f;
		const std::uint32_t count = (std::min)(data->GetBoneCount(), 1024u);
		double head = 0, all = 0;
		for (std::uint32_t b = 0; b < count; ++b) {
			const auto* list = data->GetBoneDataBoneVertData(b);
			if (!list) continue;
			double sum = 0;
			for (std::uint32_t v = 0, n = data->GetBoneDataVerts(b); v < n; ++v) sum += list[v].weight;
			all += sum;
			if (a_skin->bones[b] && IsUnder(a_skin->bones[b], a_head)) head += sum;
		}
		return all > 0 ? static_cast<float>(head / all) : -1.0f;
	}

	bool AllBonesHead(RE::NiSkinInstance* a_skin, const RE::NiAVObject* a_head)
	{
		auto* data = a_skin->skinData.get();
		if (!data || !a_skin->bones) return false;
		const std::uint32_t count = (std::min)(data->GetBoneCount(), 1024u);
		std::uint32_t good = 0;
		for (std::uint32_t b = 0; b < count; ++b) {
			if (!a_skin->bones[b]) continue;
			if (!IsUnder(a_skin->bones[b], a_head)) return false;
			++good;
		}
		return good > 0;
	}

	void Classify(Record& a_rec, const RE::NiAVObject* a_face, const RE::NiAVObject* a_head)
	{
		auto* geom = a_rec.geom.get();
		auto* skin = geom->GetGeometryRuntimeData().skinInstance.get();
		std::string slots;
		bool headSlots = false;
		if (skin) {
			const auto* rtti = skin->GetRTTI();
			const char* rn = rtti ? rtti->GetName() : nullptr;
			if (rn && std::string_view(rn) == "BSDismemberSkinInstance") {
				const auto& rd = static_cast<RE::BSDismemberSkinInstance*>(skin)->GetRuntimeData();
				if (rd.partitions && rd.numPartitions > 0 && rd.numPartitions < 64) {
					headSlots = true;
					for (std::int32_t i = 0; i < rd.numPartitions; ++i) {
						slots += (i ? "," : "") + std::to_string(rd.partitions[i].slot);
						if (!IsHeadSlot(rd.partitions[i].slot)) headSlots = false;
					}
				}
			}
		}
		if (a_face && IsUnder(geom, a_face)) {
			a_rec.head = true;
			a_rec.why = "face node";
		} else if (!skin) {
			a_rec.head = IsUnder(geom, a_head);
			a_rec.why = a_rec.head ? "attached to the head bone" : "not skinned";
		} else {
			const float w = HeadWeight(skin, a_head);
			if (w >= 0) {
				a_rec.head = w >= 0.5f || (headSlots && w >= 0.15f);
			} else {
				a_rec.head = headSlots || AllBonesHead(skin, a_head);
			}
			a_rec.why = "head weight " + (w >= 0 ? std::to_string(static_cast<int>(w * 100.0f + 0.5f)) + "%" : std::string("unknown"));
		}
		if (!slots.empty()) a_rec.why += ", slots " + slots;
	}

	void Collect(RE::NiAVObject* a_obj, std::vector<RE::BSGeometry*>& a_out, int a_depth = 0)
	{
		if (!a_obj || a_depth > 96 || a_out.size() >= kMaxShapes) return;
		if (auto* geom = a_obj->AsGeometry()) {
			a_out.push_back(geom);
			return;
		}
		if (auto* node = a_obj->AsNode())
			for (auto& child : node->GetChildren()) Collect(child.get(), a_out, a_depth + 1);
	}

	void Publish(std::unique_ptr<Table> a_table)
	{
		g_table.store(a_table.get(), std::memory_order_release);
		if (g_tableOwner) g_oldTables.emplace_back(Clock::now(), std::move(g_tableOwner));
		g_tableOwner = std::move(a_table);
	}

	void Purge(Clock::time_point a_now)
	{
		const auto expired = [&](const auto& e) { return a_now - e.first > std::chrono::seconds(5); };
		std::erase_if(g_oldTables, expired);
		std::erase_if(g_oldRecords, expired);
	}

	void ClearAddons();
	void FindAddons(RE::NiAVObject* a_obj, bool a_first, bool a_top, int a_depth);
	void CollectAddons(RE::NiAVObject* a_third, RE::NiAVObject* a_first, std::vector<RE::BSGeometry*>& a_out);

	void Clear()
	{
		ClearAddons();
		Publish(nullptr);
		for (auto& [key, rec] : g_records) g_oldRecords.emplace_back(Clock::now(), std::move(rec));
		g_records.clear();
	}

	bool Rebuild(RE::PlayerCharacter* a_player)   // returns true when the set of shapes changed
	{
		auto* root = a_player->Get3D(false);
		static const RE::BSFixedString headName("NPC Head [Head]");
		auto* head = root ? root->GetObjectByName(headName) : nullptr;
		if (!head) {
			if (!g_records.empty() || g_tableOwner) Clear();
			return false;
		}
		static const RE::BSFixedString faceName("BSFaceGenNiNodeSkinned");
		auto* face = root->GetObjectByName(faceName);

		std::vector<RE::BSGeometry*> shapes;
		Collect(root, shapes);
		CollectAddons(root, a_player->Get3D(true), shapes);
		++g_generation;
		bool changed = !g_tableOwner || g_tableOwner->headNode.get() != head;
		for (auto* geom : shapes) {
			const void* skin = geom->GetGeometryRuntimeData().skinInstance.get();
			auto it = g_records.find(geom);
			if (it != g_records.end() && it->second->skin == skin && it->second->parent == geom->parent) {
				it->second->seen = g_generation;
				continue;
			}
			auto rec = std::make_unique<Record>();
			rec->geom.reset(geom);
			rec->skin = skin;
			rec->parent = geom->parent;
			rec->seen = g_generation;
			Classify(*rec, face, head);
			if (it != g_records.end()) {
				g_oldRecords.emplace_back(Clock::now(), std::move(it->second));
				it->second = std::move(rec);
			} else {
				g_records.emplace(geom, std::move(rec));
			}
			changed = true;
		}
		for (auto it = g_records.begin(); it != g_records.end();) {
			if (it->second->seen != g_generation) {
				g_oldRecords.emplace_back(Clock::now(), std::move(it->second));
				it = g_records.erase(it);
				changed = true;
			} else {
				++it;
			}
		}
		if (changed) {
			auto table = std::make_unique<Table>();
			table->headNode.reset(head);
			for (auto& [key, rec] : g_records) {
				std::size_t i = Hash(key);
				while (table->slots[i].key) i = (i + 1) & (kTableSize - 1);
				table->slots[i] = { key, rec.get() };
			}
			Publish(std::move(table));
		}
		return changed;
	}

	// ---- diagnostics -------------------------------------------------------------------------------------------------

	void ResetCounters()
	{
		for (auto& [key, r] : g_records)
			r->mainCalls = r->otherCalls = r->hidden = r->shadowCalls = r->shadowPasses = r->depthCalls = 0;
	}

	void Report(const char* a_title)
	{
		static int count = 0;
		if (count >= kMaxReports) return;
		++count;
		float dist = -1;
		if (auto* camera = RE::PlayerCamera::GetSingleton(); camera && camera->cameraRoot && g_tableOwner && g_tableOwner->headNode)
			dist = camera->cameraRoot->world.translate.GetDistance(g_tableOwner->headNode->world.translate);
		SKSE::log::info("== report {}: {}, {} shapes, camera to head {:.1f}", count, a_title, g_records.size(), dist);
		std::vector<Record*> list;
		for (auto& [key, r] : g_records) list.push_back(r.get());
		std::sort(list.begin(), list.end(), [](const Record* a, const Record* b) {
			return a->head != b->head ? a->head : Name(a->geom.get()) < Name(b->geom.get());
		});
		for (auto* r : list) {
			auto* g = r->geom.get();
			auto* prop = g->GetGeometryRuntimeData().shaderProperty.get();
			std::string chain;   // parents with unusual state, up to the actor root
			int guard = 0;
			for (RE::NiAVObject* o = g->parent; o && guard < 24; o = o->parent, ++guard) {
				const auto fl = o->GetFlags().underlying();
				if (o == g->parent || (fl & 0x00100001u) != 0 || o->AsFadeNode())
					chain += std::format(" <{} {:X} fade {:.2f}{}>", Name(o), fl, o->GetFadeAmount(), o->AsFadeNode() ? std::format("/{:.2f}", o->AsFadeNode()->GetRuntimeData().currentFade) : std::string());
			}
			SKSE::log::info("  {} '{}' [{}] flags {:X} shader {:016X} alpha {:.2f} | view {} other {} hidden {} | shadow {} ok {} | depth {} |{}",
				r->head ? "HEAD" : "body", Name(g), r->why, g->GetFlags().underlying(),
				prop ? prop->flags.underlying() : 0ull, prop ? prop->alpha : -1.0f,
				r->mainCalls.load(), r->otherCalls.load(), r->hidden.load(), r->shadowCalls.load(), r->shadowPasses.load(), r->depthCalls.load(), chain);
		}
	}

	void Diagnose(bool a_changed, std::uint32_t a_state, Clock::time_point a_now)
	{
		static std::uint32_t last = 0xFFFFFFFF;
		static bool pending = false;
		static Clock::time_point due;
		if (a_state != last || a_changed) {
			last = a_state;
			pending = true;
			due = a_now + std::chrono::milliseconds(2500);
			ResetCounters();
		}
		if (pending && a_now >= due) {
			pending = false;
			Report(a_state == RE::CameraStates::kFirstPerson ? "first person" : a_state == RE::CameraStates::kThirdPerson ? "third person" : std::format("camera state {}", a_state).c_str());
		}
	}

	// ---- animated add-ons (wings) -----------------------------------------------------------------------------------
	// An animated armour part (own BSFadeNode with a controller manager) is moved to the first person model while the
	// camera is in first person. The engine marks the moved nodes "always draw" and leaves the mark when the part returns
	// to the body. Marked shapes are skipped in the main shadow map, so the wings lose their shadow until they are
	// equipped again. The mark is removed here, in both models.

	struct Addon
	{
		RE::NiPointer<RE::BSFadeNode> node;
		bool                          firstPersonModel = false;
	};

	std::vector<Addon> g_addons;   // main thread, refreshed by Rebuild

	bool HasControllerManager(RE::NiAVObject* a_obj)
	{
		for (auto* c = a_obj->controllers.get(); c; c = c->next.get())
			if (c->AsNiControllerManager()) return true;
		return false;
	}

	void FindAddons(RE::NiAVObject* a_obj, bool a_first, bool a_top, int a_depth)
	{
		if (!a_obj || a_depth > 96) return;
		auto* node = a_obj->AsNode();
		if (!node) return;
		if (!a_top) {
			if (auto* fade = a_obj->AsFadeNode(); fade && HasControllerManager(fade)) {
				std::vector<RE::BSGeometry*> shapes;
				Collect(fade, shapes);
				if (std::any_of(shapes.begin(), shapes.end(), [](RE::BSGeometry* g) { return g->GetGeometryRuntimeData().skinInstance != nullptr; })) {
					g_addons.push_back({ RE::NiPointer<RE::BSFadeNode>(fade), a_first });
					return;
				}
			}
		}
		for (auto& child : node->GetChildren()) FindAddons(child.get(), a_first, false, a_depth + 1);
	}

	void ClearAddons() { g_addons.clear(); }

	// adds the shapes of add-ons in the first person model to the watched list (diagnostics only)
	void CollectAddons(RE::NiAVObject* a_third, RE::NiAVObject* a_first, std::vector<RE::BSGeometry*>& a_out)
	{
		g_addons.clear();
		FindAddons(a_third, false, true, 0);
		if (a_first && a_first != a_third) FindAddons(a_first, true, true, 0);
		for (auto& a : g_addons)
			if (a.firstPersonModel) Collect(a.node.get(), a_out);
	}

	int ClearAlwaysDraw(RE::NiAVObject* a_obj, int a_depth = 0)
	{
		if (!a_obj || a_depth > 96) return 0;
		int count = 0;
		if (a_obj->GetFlags().any(RE::NiAVObject::Flag::kAlwaysDraw)) {
			a_obj->GetFlags().reset(RE::NiAVObject::Flag::kAlwaysDraw);
			++count;
		}
		if (auto* node = a_obj->AsNode())
			for (auto& child : node->GetChildren()) count += ClearAlwaysDraw(child.get(), a_depth + 1);
		return count;
	}

	// ICSE updates the body with time 0 every frame in first person. For moved add-ons that would rewind their animation,
	// so such updates are ignored for their controller managers.
	// The game passes NiUpdateData& here (as in powerof3's CommonLibSSE), not a float as this CommonLib version declares.
	// With the float the compiler was free to overwrite RDX, which broke the outro of the skills menu (cameraOutro).
	std::array<std::atomic<const void*>, 8> g_movedManagers{};

	struct ManagerUpdate
	{
		static inline void (*func)(RE::NiControllerManager*, RE::NiUpdateData*) = nullptr;

		static void thunk(RE::NiControllerManager* a_this, RE::NiUpdateData* a_data)
		{
			if (a_data && a_data->time == 0.0f)
				for (auto& m : g_movedManagers)
					if (m.load(std::memory_order_relaxed) == a_this) return;
			func(a_this, a_data);
		}
	};

	void InstallManagerHook()
	{
		HookVfunc<ManagerUpdate>(REL::Relocation<std::uintptr_t>{ RE::VTABLE_NiControllerManager[0] }.address(), 0x27, &ManagerUpdate::thunk);
	}

	void RememberManagers()   // only while the camera is in first person
	{
		std::size_t n = 0;
		for (auto& a : g_addons) {
			if (a.firstPersonModel) continue;
			for (auto* c = a.node->controllers.get(); c; c = c->next.get())
				if (auto* m = c->AsNiControllerManager(); m && n < g_movedManagers.size()) g_movedManagers[n++] = m;
		}
		for (; n < g_movedManagers.size(); ++n) g_movedManagers[n] = nullptr;
	}

	// first person: hang the add-on on the same bone of the body (third person model). The engine moves it itself on the
	// next change of the camera.
	bool MoveToBody(Addon& a, RE::NiAVObject* a_body)
	{
		auto* parent = a.node->parent;
		const auto bone = Name(parent);
		if (!parent || bone.empty()) return false;
		auto* found = a_body->GetObjectByName(parent->name);
		auto* target = found ? found->AsNode() : nullptr;
		if (!target || target == parent || IsUnder(target, a.node.get())) return false;
		const RE::NiPointer<RE::BSFadeNode> keep = a.node;
		parent->DetachChild(keep.get());
		target->AttachChild(keep.get(), true);
		a.firstPersonModel = false;
		if (g_log) SKSE::log::info("add-on '{}' moved to '{}' of the body", Name(keep.get()), bone);
		return true;
	}

	void FixAddons(RE::NiAVObject* a_body, std::uint32_t a_state, Clock::time_point a_now)
	{
		static std::uint32_t last = 0xFFFFFFFF;
		static int moves = 0;
		static Clock::time_point windowStart{};
		if (a_state != last || a_now - windowStart > std::chrono::seconds(10)) {   // a new stay in first person or a new window
			if (a_state != last) moves = 0;
			windowStart = a_now;
			last = a_state;
		}
		const bool first = a_state == RE::CameraStates::kFirstPerson;
		for (auto& a : g_addons) {
			if (a.firstPersonModel && first && g_fixAddonsFirst && a_body && moves < 6 && !a_body->GetFlags().any(RE::NiAVObject::Flag::kHidden)) {
				if (MoveToBody(a, a_body) && ++moves == 6) SKSE::log::warn("the engine keeps moving the add-on back, giving up until the next camera change");
			}
			if (!a.firstPersonModel && g_fixAddons) {
				static int lines = 0;
				const int n = ClearAlwaysDraw(a.node.get());
				if (n && g_log && lines < 40) {
					++lines;
					SKSE::log::info("add-on '{}': always-draw mark removed from {} objects", Name(a.node.get()), n);
				}
			}
		}
		if (first && g_fixAddonsFirst) {
			RememberManagers();
		} else {
			for (auto& m : g_movedManagers) m = nullptr;
		}
	}

	std::string Sequences(RE::NiAVObject* a_obj)
	{
		std::string s;
		for (auto* c = a_obj->controllers.get(); c; c = c->next.get()) {
			auto* m = c->AsNiControllerManager();
			if (!m) continue;
			for (auto& q : m->sequenceArray)
				if (q && q->state.underlying() != 0) s += std::format(", seq {} t {:.2f}", q->name.c_str() ? q->name.c_str() : "", q->lastTime);
		}
		return s;
	}

	void LogAddons(Clock::time_point a_now)
	{
		static Clock::time_point next{};
		static int lines = 0;
		if (g_addons.empty() || a_now < next || lines >= 200) return;
		next = a_now + std::chrono::seconds(3);
		for (auto& a : g_addons) {
			std::vector<RE::BSGeometry*> shapes;
			Collect(a.node.get(), shapes);
			for (auto* g : shapes) {
				auto it = g_records.find(g);
				if (it == g_records.end()) continue;
				auto& rec = *it->second;
				++lines;
				SKSE::log::info("add-on '{}' / '{}' {} person model, under '{}': view {} shadow {} ok {}, flags {:X}/{:X}{}", Name(a.node.get()), Name(g), a.firstPersonModel ? "first" : "third",
					Name(a.node->parent), rec.winMain.exchange(0), rec.winShadow.exchange(0), rec.winOk.exchange(0), a.node->GetFlags().underlying(), g->GetFlags().underlying(), Sequences(a.node.get()));
			}
		}
	}

	// ---- character editor --------------------------------------------------------------------------------------------
	// On a new game the editor opens while the camera still counts as first person, so the head would be hidden there.

	void SetRaceMenu(bool a_open)
	{
		if (g_raceMenu.exchange(a_open) != a_open && g_log) SKSE::log::info("character editor {}", a_open ? "opened, the head is shown" : "closed");
	}

	class MenuWatcher : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
	public:
		RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
		{
			if (a_event && a_event->menuName == RE::RaceSexMenu::MENU_NAME) SetRaceMenu(a_event->opening);
			return RE::BSEventNotifyControl::kContinue;
		}
	};

	// ---- timing ------------------------------------------------------------------------------------------------------

	std::atomic<bool> g_taskPending{ false };

	void Tick()   // main thread
	{
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* camera = RE::PlayerCamera::GetSingleton();
		if (!player || !camera || !camera->currentState) return;
		const auto now = Clock::now();
		const auto state = static_cast<std::uint32_t>(camera->currentState->id);
		if (state != RE::CameraStates::kTween) g_lastRealState = state;

		static Clock::time_point next{};
		if (now < next) return;
		next = now + std::chrono::milliseconds(60);
		if (auto* ui = RE::UI::GetSingleton()) SetRaceMenu(ui->IsMenuOpen(RE::RaceSexMenu::MENU_NAME));   // in case an event was missed
		const bool changed = Rebuild(player);
		Purge(now);
		FixAddons(player->Get3D(false), state, now);
		if (g_log && !g_records.empty() && state != RE::CameraStates::kTween) {
			auto* ui = RE::UI::GetSingleton();
			if (!ui || !ui->GameIsPaused()) {
				if (g_fullLog) Diagnose(changed, state, now);
				LogAddons(now);
			}
		}
	}

	void Worker()
	{
		for (;;) {
			std::this_thread::sleep_for(std::chrono::milliseconds(15));
			if (g_taskPending.exchange(true)) continue;
			SKSE::GetTaskInterface()->AddTask([] {
				Tick();
				g_taskPending = false;
			});
		}
	}

	void ReadSettings()
	{
		const auto get = [](const wchar_t* a_key, int a_default) { return static_cast<int>(GetPrivateProfileIntW(L"General", a_key, a_default, kIni)); };
		g_enable = get(L"Enable", 1) != 0;
		g_hideDepth = get(L"HideDepthPass", 0) != 0;
		g_hideReflection = get(L"HideInWaterReflection", 0) != 0;
		const float d = static_cast<float>(std::clamp(get(L"HideDistance", 30), 0, 200));
		g_distance2 = d * d;
		const int log = get(L"Log", 1);
		g_log = log != 0;
		g_fullLog = log >= 2;
		g_fixAddons = get(L"FixAddonShadow", 1) != 0;
		g_fixAddonsFirst = get(L"FixAddonShadowFirstPerson", 1) != 0;
		SKSE::log::info("settings: Enable {} HideDistance {} HideDepthPass {} HideInWaterReflection {} Log {}", g_enable.load(), d, g_hideDepth.load(), g_hideReflection.load(), g_log);
	}

	void OnMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		switch (a_msg->type) {
		case SKSE::MessagingInterface::kDataLoaded:
			ReadSettings();
			if (auto* ui = RE::UI::GetSingleton()) {
				static MenuWatcher watcher;
				ui->AddEventSink<RE::MenuOpenCloseEvent>(&watcher);
			}
			std::thread(Worker).detach();
			break;
		case SKSE::MessagingInterface::kNewGame:
		case SKSE::MessagingInterface::kPreLoadGame:
			ReadSettings();
			Clear();
			break;
		default:
			break;
		}
	}
}

extern "C" __declspec(dllexport) constinit SKSE::PluginVersionData SKSEPlugin_Version = [] {
	SKSE::PluginVersionData v;
	v.PluginVersion({ 1, 5, 0, 0 });
	v.PluginName("FirstPersonHeadShadow");
	v.AuthorName("Stani83");
	v.UsesAddressLibrary();
	v.UsesNoStructs();
	return v;
}();

extern "C" __declspec(dllexport) bool SKSEPlugin_Query(const SKSE::QueryInterface* a_skse, SKSE::PluginInfo* a_info)
{
	if (!a_skse || !a_info) {
		return false;
	}
	a_info->infoVersion = SKSE::PluginInfo::kVersion;
	a_info->name = "FirstPersonHeadShadow";
	a_info->version = REL::Version(1, 5, 0, 0).pack();
	return !a_skse->IsEditor();
}

extern "C" __declspec(dllexport) bool SKSEPlugin_Load(const SKSE::LoadInterface* a_skse)
{
	SKSE::Init(a_skse);
	SKSE::log::info("FirstPersonHeadShadow 1.5 loaded");
	InstallHooks();
	InstallManagerHook();
	SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
	return true;
}
