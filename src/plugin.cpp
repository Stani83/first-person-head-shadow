// LRVNPCUnderwear - NPCs without clothes are drawn in underwear, except in SexLab scenes and in Devious Devices belts, bras, harnesses, corsets.
// Copyright (C) 2026 Stani83. GPL-3.0-or-later (see LICENSE).
//
// TESObjectARMA::InitWornArmorAddon puts an armor addon into the biped slots of an actor. The naked body (race or actor base skin) goes
// through it as well as worn armor, so the hook at its entry can swap the body addon for a copy whose model wears underwear.
// The worn SOS genitals of the same actor are skipped only when his body really was mapped, so no hole can appear.
// The list of addons comes from Data\SKSE\Plugins\LRVNPCUnderwear.txt (written by build_npc_underwear.py).

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <Windows.h>

#include <MinHook.h>

#include <atomic>
#include <chrono>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace
{
	constexpr auto kList = "Data\\SKSE\\Plugins\\LRVNPCUnderwear.txt";
	constexpr int  kMaxReports = 80;

	using Biped = RE::BSTSmartPointer<RE::BipedAnim>;
	using InitAddon_t = void (*)(RE::TESObjectARMA*, RE::TESObjectARMO*, Biped*, RE::SEX);
	InitAddon_t g_original = nullptr;

	// filled once at kDataLoaded, read-only afterwards
	std::unordered_map<const RE::TESObjectARMA*, RE::TESObjectARMA*> g_bodies;
	std::unordered_set<const RE::TESObjectARMA*>                     g_hide;
	std::vector<RE::BGSKeyword*>                                     g_keywords;
	std::unordered_set<const RE::TESForm*>                           g_never;  // actor bases and races that are never touched
	RE::TESFaction*                                                  g_sceneFaction = nullptr;
	std::atomic<bool>                                                g_ready{ false };

	std::mutex                             g_lock;
	std::unordered_map<RE::FormID, bool>   g_state;  // last underwear decision for actors whose body was drawn
	std::atomic<int>                       g_reports{ 0 }, g_unknown{ 0 }, g_unmapped{ 0 };
	std::atomic<bool>                      g_taskQueued{ false };

	class KeywordVisitor : public RE::InventoryChanges::IItemChangeVisitor
	{
	public:
		RE::BSContainer::ForEachResult Visit(RE::InventoryEntryData* a_entry) override
		{
			const auto* object = a_entry ? a_entry->object : nullptr;
			const auto* armor = object ? object->As<RE::TESObjectARMO>() : nullptr;
			if (armor) {
				for (const auto* keyword : g_keywords) {
					if (armor->HasKeyword(keyword)) {
						found = true;
						return RE::BSContainer::ForEachResult::kStop;
					}
				}
			}
			return RE::BSContainer::ForEachResult::kContinue;
		}
		bool found = false;
	};

	bool IsExcluded(const RE::Actor* a_actor)
	{
		return a_actor->IsPlayerRef() || g_never.contains(a_actor->GetActorBase()) || g_never.contains(a_actor->GetRace());
	}

	bool WantsUnderwear(RE::Actor* a_actor)
	{
		if (g_sceneFaction && a_actor->GetFactionRank(g_sceneFaction, false) >= 1) {
			return false;
		}
		if (!g_keywords.empty()) {
			if (auto* changes = a_actor->GetInventoryChanges()) {
				KeywordVisitor visitor;
				changes->VisitWornItems(visitor);
				if (visitor.found) {
					return false;
				}
			}
		}
		return true;
	}

	bool HasMappedBody(const RE::Actor* a_actor)
	{
		const auto* skin = a_actor->GetSkin();
		auto*       race = a_actor->GetRace();
		if (!skin || !race) {
			return false;
		}
		for (const auto* addon : skin->armorAddons) {
			if (addon && g_bodies.contains(addon) && addon->IsValidRace(race)) {
				return true;
			}
		}
		return false;
	}

	RE::NiPointer<RE::TESObjectREFR> Owner(RE::BipedAnim* a_biped)
	{
		if (auto ref = a_biped->actorRef.get()) {
			return ref;
		}
		for (RE::NiAVObject* node = a_biped->root; node; node = node->parent) {
			if (auto* ref = node->GetUserData()) {
				return RE::NiPointer<RE::TESObjectREFR>(ref);
			}
		}
		return nullptr;
	}

	void InitAddon(RE::TESObjectARMA* a_addon, RE::TESObjectARMO* a_armor, Biped* a_biped, RE::SEX a_sex)
	{
		if (g_ready.load(std::memory_order_acquire) && a_addon && a_biped && a_biped->get()) {
			const auto body = g_bodies.find(a_addon);
			const bool genitals = body == g_bodies.end() && g_hide.contains(a_addon);
			if (body != g_bodies.end() || genitals) {
				const auto ref = Owner(a_biped->get());
				auto*      actor = ref ? ref->As<RE::Actor>() : nullptr;
				if (!actor && g_unknown.fetch_add(1) < 10) {
					SKSE::log::warn("addon {:08X}: the actor is unknown", a_addon->GetFormID());
				}
				if (actor && !IsExcluded(actor)) {
					const bool underwear = WantsUnderwear(actor);
					if (genitals) {
						if (underwear && HasMappedBody(actor)) {
							return;
						}
					} else {
						{
							std::lock_guard guard(g_lock);
							g_state[actor->GetFormID()] = underwear;
						}
						if (g_reports.fetch_add(1) < kMaxReports) {
							SKSE::log::info("{:08X} '{}' sex {}: body {:08X} -> {:08X}{}", actor->GetFormID(), actor->GetName(), static_cast<int>(a_sex), a_addon->GetFormID(),
								underwear ? body->second->GetFormID() : a_addon->GetFormID(), a_armor && a_armor == actor->GetSkin() ? "" : " (not the skin armor)");
						}
						if (underwear) {
							return g_original(body->second, a_armor, a_biped, a_sex);
						}
					}
				}
			} else if (g_unmapped.load() < kMaxReports && a_addon->HasPartOf(RE::BGSBipedObjectForm::BipedObjectSlot::kBody)) {
				// diagnostics: naked bodies that are not in the list
				const auto ref = Owner(a_biped->get());
				auto*      actor = ref ? ref->As<RE::Actor>() : nullptr;
				if (actor && !actor->IsPlayerRef() && a_armor == actor->GetSkin() && actor->HasKeywordString("ActorTypeNPC")) {
					++g_unmapped;
					SKSE::log::info("{:08X} '{}': body {:08X} is not in the list, model {}", actor->GetFormID(), actor->GetName(), a_addon->GetFormID(), a_addon->bipedModels[a_sex == RE::SEX::kFemale ? 1 : 0].GetModel());
				}
			}
		}
		g_original(a_addon, a_armor, a_biped, a_sex);
	}

	void Update3D(RE::Actor* a_actor)
	{
		using func_t = bool (*)(RE::Actor*);
		static REL::Relocation<func_t> func{ RELOCATION_ID(19316, 19743) };
		func(a_actor);
	}

	// Scene start and end or a device do not always redraw a body that is already naked: redraw it when the decision has changed.
	void CheckActors()
	{
		auto* ui = RE::UI::GetSingleton();
		auto* lists = RE::ProcessLists::GetSingleton();
		if (!lists || !ui || ui->GameIsPaused()) {
			return;
		}
		std::vector<RE::NiPointer<RE::Actor>> changed;
		for (auto& handle : lists->highActorHandles) {
			const auto actor = handle.get();
			if (!actor || IsExcluded(actor.get()) || !actor->Is3DLoaded()) {
				continue;
			}
			bool last;
			{
				std::lock_guard guard(g_lock);
				const auto      it = g_state.find(actor->GetFormID());
				if (it == g_state.end()) {
					continue;
				}
				last = it->second;
			}
			const bool now = WantsUnderwear(actor.get());
			if (now != last) {
				std::lock_guard guard(g_lock);
				g_state[actor->GetFormID()] = now;
				changed.push_back(actor);
			}
		}
		for (const auto& actor : changed) {
			SKSE::log::info("{:08X} '{}': redraw", actor->GetFormID(), actor->GetName());
			Update3D(actor.get());
		}
	}

	void Worker()
	{
		for (;;) {
			std::this_thread::sleep_for(std::chrono::seconds(1));
			if (!g_taskQueued.exchange(true)) {
				SKSE::GetTaskInterface()->AddTask([] {
					CheckActors();
					g_taskQueued = false;
				});
			}
		}
	}

	RE::TESForm* Find(std::string_view a_text)
	{
		const auto bar = a_text.rfind('|');
		if (bar == std::string_view::npos) {
			return nullptr;
		}
		const auto id = static_cast<RE::FormID>(std::strtoul(std::string(a_text.substr(bar + 1)).c_str(), nullptr, 16));
		return RE::TESDataHandler::GetSingleton()->LookupForm(id, a_text.substr(0, bar));
	}

	void ReadList()
	{
		std::ifstream file(kList);
		if (!file) {
			SKSE::log::error("{} not found, nothing will be changed", kList);
			return;
		}
		int         missing = 0;
		std::string line;
		while (std::getline(file, line)) {
			while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
				line.pop_back();
			}
			if (line.empty() || line.front() == '#') {
				continue;
			}
			// kind <tab> form [<tab> form]
			const auto tab = line.find('\t');
			if (tab == std::string::npos) {
				continue;
			}
			const std::string_view all(line);
			const auto             kind = all.substr(0, tab);
			auto                   first = all.substr(tab + 1);
			std::string_view       second;
			if (const auto next = first.find('\t'); next != std::string_view::npos) {
				second = first.substr(next + 1);
				first = first.substr(0, next);
			}
			auto* form = Find(first);
			bool  ok = false;
			if (kind == "body") {
				auto* from = form ? form->As<RE::TESObjectARMA>() : nullptr;
				auto* other = Find(second);
				auto* to = other ? other->As<RE::TESObjectARMA>() : nullptr;
				if (from && to) {
					g_bodies[from] = to;
					ok = true;
				}
			} else if (kind == "hide") {
				if (auto* addon = form ? form->As<RE::TESObjectARMA>() : nullptr) {
					g_hide.insert(addon);
					ok = true;
				}
			} else if (kind == "keyword") {
				if (auto* keyword = form ? form->As<RE::BGSKeyword>() : nullptr) {
					g_keywords.push_back(keyword);
					ok = true;
				}
			} else if (kind == "never") {
				if (form) {
					g_never.insert(form);
					ok = true;
				}
			} else if (kind == "faction") {
				g_sceneFaction = form ? form->As<RE::TESFaction>() : nullptr;
				ok = g_sceneFaction != nullptr;
			}
			if (!ok) {
				++missing;
				SKSE::log::warn("not found: {}", line);
			}
		}
		SKSE::log::info("list: bodies {}, genitals {}, keywords {}, never touched {}, scene faction {}, not found {}", g_bodies.size(), g_hide.size(), g_keywords.size(), g_never.size(), g_sceneFaction != nullptr, missing);
	}

	void Install()
	{
		REL::Relocation<std::uintptr_t> target{ RELOCATION_ID(17361, 17759) };
		auto*                           address = reinterpret_cast<void*>(target.address());
		if (const auto init = MH_Initialize(); init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) {
			SKSE::log::error("MinHook: {}", MH_StatusToString(init));
			return;
		}
		auto status = MH_CreateHook(address, reinterpret_cast<void*>(&InitAddon), reinterpret_cast<void**>(&g_original));
		if (status == MH_OK) {
			status = MH_EnableHook(address);
		}
		if (status != MH_OK) {
			SKSE::log::error("InitWornArmorAddon hook: {}", MH_StatusToString(status));
			return;
		}
		SKSE::log::info("InitWornArmorAddon hook installed");
		g_ready.store(true, std::memory_order_release);
		std::thread(Worker).detach();
	}

	void OnMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		switch (a_msg->type) {
		case SKSE::MessagingInterface::kDataLoaded:
			ReadList();
			if (!g_bodies.empty()) {
				Install();
			}
			break;
		case SKSE::MessagingInterface::kNewGame:
		case SKSE::MessagingInterface::kPreLoadGame:
			{
				std::lock_guard guard(g_lock);
				g_state.clear();
			}
			break;
		default:
			break;
		}
	}
}

extern "C" __declspec(dllexport) constinit SKSE::PluginVersionData SKSEPlugin_Version = [] {
	SKSE::PluginVersionData v;
	v.PluginVersion({ 1, 1, 0, 0 });
	v.PluginName("LRVNPCUnderwear");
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
	a_info->name = "LRVNPCUnderwear";
	a_info->version = REL::Version(1, 1, 0, 0).pack();
	return !a_skse->IsEditor();
}

extern "C" __declspec(dllexport) bool SKSEPlugin_Load(const SKSE::LoadInterface* a_skse)
{
	SKSE::Init(a_skse);
	SKSE::log::info("LRVNPCUnderwear 1.1 loaded");
	SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
	return true;
}
