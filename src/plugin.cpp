// LRVRedressTrace - diagnostics: writes down who makes NPCs put armor on (call stack with DLL names, running Papyrus scripts). Changes nothing in the game.
// Copyright (C) 2026 Stani83. GPL-3.0-or-later (see LICENSE).

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <Windows.h>

#include <MinHook.h>

#include <atomic>
#include <format>
#include <string>

namespace
{
	constexpr int kMaxLines = 6000;

	std::atomic_int   g_lines{ 0 };
	std::atomic_ulong g_mainThread{ 0 };

	bool Allowed()
	{
		return g_lines.fetch_add(1) < kMaxLines;
	}

	std::string Frame(void* a_address)
	{
		HMODULE module = nullptr;
		if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(a_address), &module) || !module) {
			return std::format("?{:X}", reinterpret_cast<std::uintptr_t>(a_address));
		}
		char       path[MAX_PATH]{};
		const auto length = GetModuleFileNameA(module, path, MAX_PATH);
		std::string name(path, length);
		if (const auto slash = name.find_last_of("\\/"); slash != std::string::npos) {
			name.erase(0, slash + 1);
		}
		return std::format("{}+{:X}", name, reinterpret_cast<std::uintptr_t>(a_address) - reinterpret_cast<std::uintptr_t>(module));
	}

	void LogStack()
	{
		void*      frames[48]{};
		const auto count = RtlCaptureStackBackTrace(2, 48, frames, nullptr);
		std::string line;
		for (USHORT i = 0; i < count; ++i) {
			line += (i ? " < " : "");
			line += Frame(frames[i]);
		}
		SKSE::log::info("    stack: {}", line);
	}

	void LogScripts()
	{
		if (GetCurrentThreadId() == g_mainThread.load()) {
			return;  // scripts run on their own threads, the lock is not taken on the main one
		}
		auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
		if (!vm) {
			return;
		}
		RE::BSSpinLockGuard guard(vm->runningStacksLock);
		int                 shown = 0;
		for (auto& [id, stack] : vm->allRunningStacks) {
			if (!stack || !stack->top || stack->state != RE::BSScript::Stack::State::kRunning) {
				continue;
			}
			std::string line;
			int         depth = 0;
			for (auto* frame = stack->top; frame && depth < 8; frame = frame->previousFrame, ++depth) {
				if (const auto* function = frame->owningFunction.get()) {
					line += (depth ? " < " : "");
					line += std::format("{}.{}", function->GetObjectTypeName().c_str(), function->GetName().c_str());
				}
			}
			SKSE::log::info("    script {:X}: {}", id, line);
			if (++shown >= 12) {
				break;
			}
		}
	}

	std::string Who(const RE::TESObjectREFR* a_ref)
	{
		return a_ref ? std::format("{:08X} '{}'", a_ref->GetFormID(), a_ref->GetName()) : "none";
	}

	bool Interesting(const RE::Actor* a_actor, const RE::TESForm* a_item)
	{
		return a_actor && !a_actor->IsPlayerRef() && a_item && a_item->Is(RE::FormType::Armor) && a_actor->Is3DLoaded();
	}

	// every request to put an item on
	using Equip_t = void (*)(RE::ActorEquipManager*, RE::Actor*, RE::TESBoundObject*, RE::ExtraDataList*, std::uint32_t, const RE::BGSEquipSlot*, bool, bool, bool, bool);
	Equip_t g_equip = nullptr;

	void Equip(RE::ActorEquipManager* a_this, RE::Actor* a_actor, RE::TESBoundObject* a_item, RE::ExtraDataList* a_extra, std::uint32_t a_count, const RE::BGSEquipSlot* a_slot, bool a_queue, bool a_force, bool a_sounds, bool a_now)
	{
		if (Interesting(a_actor, a_item) && Allowed()) {
			SKSE::log::info("EQUIP {} <- {:08X} '{}' queue {} force {} thread {}", Who(a_actor), a_item->GetFormID(), a_item->GetName(), a_queue, a_force, GetCurrentThreadId() == g_mainThread.load() ? "main" : "other");
			LogStack();
			LogScripts();
		}
		g_equip(a_this, a_actor, a_item, a_extra, a_count, a_slot, a_queue, a_force, a_sounds, a_now);
	}

	// engine functions with unknown arguments: all of them are passed on
	using Any_t = std::uintptr_t (*)(std::uintptr_t, std::uintptr_t, std::uintptr_t, std::uintptr_t, std::uintptr_t, std::uintptr_t, std::uintptr_t, std::uintptr_t);
	Any_t g_gear = nullptr;
	Any_t g_reset = nullptr;

	std::uintptr_t Gear(std::uintptr_t a1, std::uintptr_t a2, std::uintptr_t a3, std::uintptr_t a4, std::uintptr_t a5, std::uintptr_t a6, std::uintptr_t a7, std::uintptr_t a8)
	{
		if (Allowed()) {
			SKSE::log::info("UPDATE WORN GEAR {:X} {:X} {:X} {:X}", a1, a2, a3, a4);
			LogStack();
		}
		return g_gear(a1, a2, a3, a4, a5, a6, a7, a8);
	}

	std::uintptr_t Reset(std::uintptr_t a1, std::uintptr_t a2, std::uintptr_t a3, std::uintptr_t a4, std::uintptr_t a5, std::uintptr_t a6, std::uintptr_t a7, std::uintptr_t a8)
	{
		if (Allowed()) {
			SKSE::log::info("RESET CHECK {:X} {:X}", a1, a2);
			LogStack();
		}
		return g_reset(a1, a2, a3, a4, a5, a6, a7, a8);
	}

	// what was really put on or taken off
	class EquipSink : public RE::BSTEventSink<RE::TESEquipEvent>
	{
	public:
		RE::BSEventNotifyControl ProcessEvent(const RE::TESEquipEvent* a_event, RE::BSTEventSource<RE::TESEquipEvent>*) override
		{
			if (a_event && a_event->actor) {
				const auto* actor = a_event->actor->As<RE::Actor>();
				const auto* item = RE::TESForm::LookupByID(a_event->baseObject);
				if (Interesting(actor, item) && Allowed()) {
					SKSE::log::info("{} {} : {:08X} '{}'", a_event->equipped ? "PUT ON" : "TOOK OFF", Who(actor), item->GetFormID(), item->GetName());
					LogStack();
				}
			}
			return RE::BSEventNotifyControl::kContinue;
		}
	};

	template <class T>
	void Hook(REL::RelocationID a_id, T a_hook, T* a_original, const char* a_name)
	{
		auto* address = reinterpret_cast<void*>(a_id.address());
		auto  status = MH_CreateHook(address, reinterpret_cast<void*>(a_hook), reinterpret_cast<void**>(a_original));
		if (status == MH_OK) {
			status = MH_EnableHook(address);
		}
		SKSE::log::info("{} hook: {}", a_name, MH_StatusToString(status));
	}

	void OnMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		if (a_msg->type == SKSE::MessagingInterface::kDataLoaded) {
			g_mainThread = GetCurrentThreadId();
			if (const auto init = MH_Initialize(); init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) {
				SKSE::log::error("MinHook: {}", MH_StatusToString(init));
				return;
			}
			Hook<Equip_t>(RELOCATION_ID(37938, 38894), &Equip, &g_equip, "EquipObject");
			Hook<Any_t>(RELOCATION_ID(24234, 418622), &Gear, &g_gear, "UpdateWornGear");
			Hook<Any_t>(RELOCATION_ID(36332, 37322), &Reset, &g_reset, "ResetInventory caller");
			static EquipSink sink;
			RE::ScriptEventSourceHolder::GetSingleton()->AddEventSink<RE::TESEquipEvent>(&sink);
		} else if (a_msg->type == SKSE::MessagingInterface::kPostLoadGame) {
			g_mainThread = GetCurrentThreadId();
			g_lines = 0;
			SKSE::log::info("===== GAME LOADED =====");
		}
	}
}

extern "C" __declspec(dllexport) constinit SKSE::PluginVersionData SKSEPlugin_Version = [] {
	SKSE::PluginVersionData v;
	v.PluginVersion({ 1, 0, 0, 0 });
	v.PluginName("LRVRedressTrace");
	v.AuthorName("Stani83");
	v.UsesAddressLibrary();
	v.UsesNoStructs();
	return v;
}();

extern "C" __declspec(dllexport) bool SKSEPlugin_Load(const SKSE::LoadInterface* a_skse)
{
	SKSE::Init(a_skse);
	spdlog::set_pattern("[%H:%M:%S.%e] [%t] %v");
	SKSE::log::info("LRVRedressTrace 1.0 loaded");
	SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
	return true;
}
