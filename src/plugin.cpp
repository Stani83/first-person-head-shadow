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
	std::atomic<float> g_distance2{ 30.0f * 30.0f };
	bool               g_log = true;
	bool               g_fullLog = false;
	bool               g_wingTest = false;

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

	// ---- animated add-ons (wings): own fade node inside the actor; their shadow is lost after first person -------------

	struct Baseline
	{
		bool          valid = false;
		std::uint32_t nodeFlags = 0, geomFlags = 0;
		std::uint64_t shaderFlags = 0;
		std::uint16_t alphaFlags = 0;
		std::uint8_t  alphaThreshold = 0;
		RE::BSFadeNode::RUNTIME_DATA fade{};
	};

	struct Addon
	{
		RE::NiPointer<RE::BSFadeNode> node;
		RE::NiPointer<RE::BSGeometry> geom;
		Record*                       rec = nullptr;
		Baseline                      base;
		bool                          seenFirst = false;
	};

	std::vector<Addon> g_addons;   // main thread
	bool               g_wasFirst = false;
	bool               g_addonsStale = false;
	int                g_step = -1;
	Clock::time_point  g_stepAt{};

	void ClearAddons()
	{
		g_addons.clear();
		g_step = -1;
		g_addonsStale = true;
	}

	std::string Describe(const Addon& a)
	{
		std::string s;
		auto* prop = a.geom->GetGeometryRuntimeData().shaderProperty.get();
		auto* alpha = a.geom->GetGeometryRuntimeData().alphaProperty.get();
		auto* skin = a.geom->GetGeometryRuntimeData().skinInstance.get();
		s += std::format("node {:X}/{:X} fade {:.2f} raw", a.node->GetFlags().underlying(), a.node->GetFlags02(), a.node->GetFadeAmount());
		const auto* raw = reinterpret_cast<const std::uint32_t*>(&a.node->GetRuntimeData());
		for (int i = 0; i < 12; ++i) s += std::format(" {:X}", raw[i]);
		s += std::format(" | geom {:X}/{:X} fade {:.2f}", a.geom->GetFlags().underlying(), a.geom->GetFlags02(), a.geom->GetFadeAmount());
		if (prop) s += std::format(" | shader {:X} alpha {:.2f} fadeNode '{}' lights {}", prop->flags.underlying(), prop->alpha, Name(prop->fadeNode), prop->lightData ? prop->lightData->lights.size() : 0u);
		if (alpha) s += std::format(" | alphaProp {:X} thr {}", alpha->alphaFlags, alpha->alphaThreshold);
		if (skin) s += std::format(" | skin root '{}'", Name(skin->rootParent));
		const auto rel = a.geom->worldBound.center - a.node->world.translate;
		s += std::format(" | bound r {:.0f} off {:.0f} node r {:.0f}", a.geom->worldBound.radius, rel.Length(), a.node->worldBound.radius);
		for (auto* c = a.node->controllers.get(); c; c = c->next.get()) {
			auto* m = c->AsNiControllerManager();
			if (!m) continue;
			for (auto& q : m->sequenceArray)
				if (q && q->state.underlying() != 0) s += std::format(" | seq {} st {} t {:.2f} w {:.2f}", q->name.c_str() ? q->name.c_str() : "", q->state.underlying(), q->lastTime, q->seqWeight);
		}
		return s;
	}

	void LogAddons(const char* a_title)
	{
		for (auto& a : g_addons)
			SKSE::log::info("ADDON [{}] '{}': view {} shadow {} ok {} pass {:X} | {}", a_title, Name(a.node.get()), a.rec->winMain.exchange(0), a.rec->winShadow.exchange(0), a.rec->winOk.exchange(0), a.rec->lastPass.load(), Describe(a));
	}

	void FindAddons(RE::NiAVObject* a_root)
	{
		std::vector<Addon> list;
		for (auto& [key, rec] : g_records) {
			auto* geom = rec->geom.get();
			if (!geom->GetGeometryRuntimeData().skinInstance) continue;
			RE::BSFadeNode* nested = nullptr;
			int guard = 0;
			for (RE::NiAVObject* o = geom->parent; o && o != a_root && guard < 64; o = o->parent, ++guard)
				if (auto* f = o->AsFadeNode()) nested = f;
			if (!nested) continue;
			Addon a;
			for (auto& old : g_addons)
				if (old.geom.get() == geom) a = old;
			a.node.reset(nested);
			a.geom.reset(geom);
			a.rec = rec.get();
			list.push_back(std::move(a));
		}
		g_addons = std::move(list);
	}

	bool ApplyStep(int a_step)
	{
		for (auto& a : g_addons) {
			auto* prop = a.geom->GetGeometryRuntimeData().shaderProperty.get();
			auto* alpha = a.geom->GetGeometryRuntimeData().alphaProperty.get();
			switch (a_step) {
			case 1:   // visibility and fade
				for (RE::NiAVObject* o : { static_cast<RE::NiAVObject*>(a.node.get()), static_cast<RE::NiAVObject*>(a.geom.get()) }) {
					o->GetFlags().reset(RE::NiAVObject::Flag::kHidden, RE::NiAVObject::Flag::kNotVisible);
					o->GetFadeAmount() = 1.0f;
				}
				a.node->GetFlags().set(RE::NiAVObject::Flag::kIgnoreFade);
				if (a.base.valid) a.node->GetRuntimeData() = a.base.fade;
				a.node->GetRuntimeData().currentFade = 1.0f;
				break;
			case 2:   // shader flag and lights
				if (prop) {
					prop->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kCastShadows, false);
					prop->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kCastShadows, true);
					if (prop->lightData) prop->lightData->lightListChanged = true;
				}
				break;
			case 3:   // transparency
				if (alpha) {
					alpha->alphaFlags = a.base.valid ? a.base.alphaFlags : 0x12EC;
					alpha->alphaThreshold = a.base.valid ? a.base.alphaThreshold : 5;
				}
				break;
			case 4: {   // full update
				RE::NiUpdateData data;
				data.time = 0;
				data.flags = RE::NiUpdateData::Flag::kDirty;
				a.node->Update(data);
				break;
			}
			case 5: {   // attach again
				if (auto* parent = a.node->parent) {
					RE::NiPointer<RE::BSFadeNode> keep = a.node;
					parent->DetachChild(keep.get());
					parent->AttachChild(keep.get(), true);
					RE::NiUpdateData data;
					data.time = 0;
					data.flags = RE::NiUpdateData::Flag::kNone;
					keep->Update(data);
				}
				break;
			}
			default:
				return false;
			}
		}
		return true;
	}

	void Notify(const std::string& a_text)
	{
		RE::SendHUDMessage::ShowHUDMessage(a_text.c_str(), nullptr, false);
	}

	void WatchAddons(RE::NiAVObject* a_root, std::uint32_t a_state, bool a_changed, Clock::time_point a_now)
	{
		if (a_changed) FindAddons(a_root);
		if (g_addons.empty()) {
			g_step = -1;
			g_wasFirst = a_state == RE::CameraStates::kFirstPerson;
			return;
		}
		static std::uint32_t last = 0xFFFFFFFF;
		static Clock::time_point nextLog{};
		if (a_changed || a_state != last) {
			LogAddons(a_changed ? "shapes changed" : std::format("leaving camera state {}", last).c_str());
			nextLog = a_now + std::chrono::seconds(1);
		}
		if (a_state == RE::CameraStates::kFirstPerson) {
			g_wasFirst = true;
			g_step = -1;
			for (auto& a : g_addons) a.seenFirst = true;
		} else if (a_state == RE::CameraStates::kThirdPerson) {
			if (g_wasFirst) {
				g_wasFirst = false;
				g_step = 0;
				g_stepAt = a_now + std::chrono::seconds(4);
			}
			for (auto& a : g_addons) {
				if (a.base.valid || a.seenFirst || g_step >= 0 || a_now < nextLog) continue;
				auto* prop = a.geom->GetGeometryRuntimeData().shaderProperty.get();
				auto* alpha = a.geom->GetGeometryRuntimeData().alphaProperty.get();
				a.base = { true, a.node->GetFlags().underlying(), a.geom->GetFlags().underlying(), prop ? prop->flags.underlying() : 0,
					alpha ? alpha->alphaFlags : std::uint16_t{ 0 }, alpha ? alpha->alphaThreshold : std::uint8_t{ 0 }, a.node->GetRuntimeData() };
				SKSE::log::info("ADDON baseline: {}", Describe(a));
			}
			if (g_step >= 0 && a_now >= g_stepAt) {
				LogAddons(g_step == 0 ? "before the test" : std::format("after step {}", g_step).c_str());
				++g_step;
				if (!g_wingTest || !ApplyStep(g_step)) {
					if (g_wingTest) Notify("Тень крыльев: проверка закончена");
					g_step = -1;
				} else {
					SKSE::log::info("ADDON step {} applied", g_step);
					Notify(std::format("Тень крыльев: шаг {}", g_step));
					g_stepAt = a_now + std::chrono::seconds(6);
				}
			}
		}
		last = a_state;
		if (a_now >= nextLog) {
			static int lines = 0;
			nextLog = a_now + std::chrono::seconds(1);
			if (lines < 400) { ++lines; LogAddons(std::format("state {}", a_state).c_str()); }
		}
	}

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
		const bool changed = Rebuild(player);
		Purge(now);
		if (changed) g_addonsStale = true;   // records were replaced: addon pointers must be refreshed before use
		if (g_log && !g_records.empty() && state != RE::CameraStates::kTween) {
			auto* ui = RE::UI::GetSingleton();
			if (!ui || !ui->GameIsPaused()) {
				if (g_fullLog) Diagnose(changed, state, now);
				if (auto* root = player->Get3D(false)) WatchAddons(root, state, changed || g_addonsStale, now);
				g_addonsStale = false;
			} else if (changed) {
				g_addonsStale = true;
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
		g_wingTest = get(L"WingTest", 0) != 0;
		SKSE::log::info("settings: Enable {} HideDistance {} HideDepthPass {} HideInWaterReflection {} Log {}", g_enable.load(), d, g_hideDepth.load(), g_hideReflection.load(), g_log);
	}

	void OnMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		switch (a_msg->type) {
		case SKSE::MessagingInterface::kDataLoaded:
			ReadSettings();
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
	v.PluginVersion({ 1, 1, 0, 0 });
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
	a_info->version = REL::Version(1, 1, 0, 0).pack();
	return !a_skse->IsEditor();
}

extern "C" __declspec(dllexport) bool SKSEPlugin_Load(const SKSE::LoadInterface* a_skse)
{
	SKSE::Init(a_skse);
	SKSE::log::info("FirstPersonHeadShadow 1.1 loaded");
	InstallHooks();
	SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
	return true;
}
