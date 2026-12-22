// HMD-locked HUD for Skyrim VR.
//
// Copies chosen elements of the vanilla HUD (read from the game's kHUDMENU
// texture) onto a head-locked panel shown through ImGui VR Helper's HUD
// mode, each placed and sized as the JSON config says.
//
// The HUD's Flash movie is never modified. Anything else that displays the
// HUD texture (the vanilla HUD meshes, VRIK's compass, the floating enemy
// health bar) sees the HUD exactly as vanilla lays it out.
//
// The settings window opens with F10, by holding both hands near your face
// and pressing grip four times, or from ImGui VR Helper's Shift+F4 menu. Its
// debug button writes every HUD element's position and the VR scene's HUD
// nodes to the log, for troubleshooting.

#include <RE/Skyrim.h>
#include <REL/Relocation.h>
#include <SKSE/SKSE.h>

#include <spdlog/sinks/basic_file_sink.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <map>
#include <numeric>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifndef NOMINMAX
#	define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#	define WIN32_LEAN_AND_MEAN
#endif
#include <d3d11.h>
#include <dxgi.h>

#include <openvr.h>

#include <nlohmann/json.hpp>

#include "ImGuiVRHelperClientSDK.h"

#include "HMDHUD_API.h"
#include "Uvi_ImGuiVR_Settings.h"

using namespace std::literals;
using json = nlohmann::json;

namespace logger = SKSE::log;

namespace Plugin
{
	inline constexpr std::string_view NAME = "SkyrimVR-HMD_HUD"sv;
	inline constexpr const char*      VERSION = "1.1.0";
}

namespace
{
	void InitializeLog()
	{
		auto path = logger::log_directory();
		if (!path) {
			return;
		}

		*path /= std::string(Plugin::NAME) + ".log";
		auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);

		auto log = std::make_shared<spdlog::logger>("global log"s, std::move(sink));
		log->set_level(spdlog::level::info);
		log->flush_on(spdlog::level::info);

		spdlog::set_default_logger(std::move(log));
		spdlog::set_pattern("[%H:%M:%S.%e] [%l] %v"s);
	}

	// ---- Config -------------------------------------------------------------

	// The HUD movie's stage is 1024x1024 (from the SWF header) and is drawn
	// 1:1 into the square kHUDMENU texture. Positions in the config are
	// fractions of it, 0 to 1, which are also fractions of our panel.
	constexpr double kStageSize = 1024.0;

	// Extra margin around each element's box, so glows and outlines that
	// stick out a little aren't clipped.
	constexpr double kPad = 0.003;

	// Every .json file in this folder is loaded, in alphabetical order. Later
	// files override earlier ones setting by setting, and element by element
	// (matched by "path"), so a small file can change just a few things.
	constexpr const char* kConfigDir = "Data/SKSE/Plugins/SkyrimVR-HMD_HUD";
	constexpr const char* kDefaultFile = "00_default.json";
	constexpr const char* kUserFile = "99_user.json";  // written by the settings window
	constexpr const char* kHudRoot = "_root.HUDMovieBaseInstance.";

	// An element's full path in the HUD movie. Paths are relative to
	// HUDMovieBaseInstance, except ones starting with "_root.", which reach
	// anything else in the movie (widgets other mods add, for example).
	std::string FullHudPath(const std::string& a_path)
	{
		return a_path.rfind("_root.", 0) == 0 ? a_path : kHudRoot + a_path;
	}

	// ---- Conditions other mods add (see HMDHUD_API.h) --------------------
	//
	// A condition is an on/off state another plugin owns, like "Visor down".
	// Registered and switched through SKSE messages; not saved (the owning
	// plugin re-registers it each session). A condition that hasn't been
	// registered (its mod isn't installed) counts as on.
	struct Condition
	{
		std::string id;
		std::string label;     // what "on" is called, e.g. "Visor down"
		bool        active = false;
		std::string labelOff;  // what "off" is called, e.g. "Visor up"
		std::string owner;     // the plugin that registered it
	};
	std::mutex             g_conditionsMutex;
	std::vector<Condition> g_conditions;  // guarded by g_conditionsMutex

	bool ConditionOn(const std::string& a_id)
	{
		std::scoped_lock lk{ g_conditionsMutex };
		for (const auto& c : g_conditions) {
			if (c.id == a_id) {
				return c.active;
			}
		}
		return true;  // not registered: its mod isn't installed
	}

	std::vector<Condition> Conditions()
	{
		std::scoped_lock lk{ g_conditionsMutex };
		return g_conditions;
	}

	// ---- Values for custom meters, set by scripts and plugins ---------------
	//
	// A mod's Papyrus script (HeadLockedHUD.psc) or SKSE plugin (HMDHUD_API.h)
	// sets a meter's value by id; the meter is drawn by the element
	// "@meter:<id>", added automatically the first time the meter is
	// registered or set. Not saved: scripts set their meters each session.
	struct MeterValue
	{
		std::string label;
		float       value = 0.0f;  // 0 = empty, 1 = full
		bool        flashing = false;
		bool        visible = true;
	};
	std::mutex                                  g_meterMutex;
	std::unordered_map<std::string, MeterValue> g_meterValues;  // by id; guarded by g_meterMutex

	void UpdateMeterValue(const std::string& a_id, const std::optional<std::string>& a_label, std::optional<float> a_value,
		std::optional<bool> a_flashing, std::optional<bool> a_visible)
	{
		if (a_id.empty()) {
			return;
		}
		std::scoped_lock lk{ g_meterMutex };
		auto [it, isNew] = g_meterValues.try_emplace(a_id);
		auto& m = it->second;
		if (a_label && !a_label->empty()) {
			m.label = *a_label;
		}
		if (a_value) {
			m.value = std::clamp(*a_value, 0.0f, 1.0f);
		}
		if (a_flashing) {
			m.flashing = *a_flashing;
		}
		if (a_visible) {
			m.visible = *a_visible;
		}
		if (isNew) {
			logger::info("Custom meter registered: {}{}", a_id, m.label.empty() ? "" : " (\"" + m.label + "\")");
		}
	}

	std::optional<MeterValue> MeterValueOf(const std::string& a_id)
	{
		std::scoped_lock lk{ g_meterMutex };
		if (auto it = g_meterValues.find(a_id); it != g_meterValues.end()) {
			return it->second;
		}
		return std::nullopt;
	}

	std::string ConditionLabel(const std::string& a_id)
	{
		std::scoped_lock lk{ g_conditionsMutex };
		for (const auto& c : g_conditions) {
			if (c.id == a_id) {
				return c.label;
			}
		}
		return a_id + " (mod not installed)";
	}

	// A reference to one side of a state, as stored in the config for the
	// whole HUD ("activeWhen") and for vanilla meshes: "<id>" for while it's
	// on, "whileNot:<id>" for while it's off ("while:<id>" also means on).
	std::pair<std::string, bool> ParseStateRef(const std::string& a_ref)
	{
		if (a_ref.rfind("whileNot:", 0) == 0) {
			return { a_ref.substr(9), true };
		}
		if (a_ref.rfind("while:", 0) == 0) {
			return { a_ref.substr(6), false };
		}
		return { a_ref, false };
	}
	std::string StateRef(const std::string& a_id, bool a_off) { return a_off ? "whileNot:" + a_id : a_id; }

	// Whether one side of a state applies now. A state whose mod isn't
	// installed always counts as applying, so layouts still work without it.
	bool StateSideOn(const std::string& a_id, bool a_off)
	{
		std::scoped_lock lk{ g_conditionsMutex };
		for (const auto& c : g_conditions) {
			if (c.id == a_id) {
				return c.active != a_off;
			}
		}
		return true;
	}
	bool StateRefOn(const std::string& a_ref)
	{
		const auto [id, off] = ParseStateRef(a_ref);
		return StateSideOn(id, off);
	}

	// What a state's "off" side is called.
	std::string ConditionOffLabel(const std::string& a_id)
	{
		std::scoped_lock lk{ g_conditionsMutex };
		for (const auto& c : g_conditions) {
			if (c.id == a_id) {
				return c.labelOff.empty() ? "not " + c.label : c.labelOff;
			}
		}
		return "not " + a_id + " (mod not installed)";
	}

	// The plugin that registered a state (for "controlled by" notes).
	std::string ConditionOwner(const std::string& a_id)
	{
		std::scoped_lock lk{ g_conditionsMutex };
		for (const auto& c : g_conditions) {
			if (c.id == a_id) {
				return c.owner;
			}
		}
		return {};
	}

	// When an element shows. "Hidden" never shows it. Otherwise it shows
	// while ANY of the ticked situations applies; with none ticked, it
	// always shows. Saved as a comma-separated "show" list, e.g.
	// "combat,palmUp" (a single word, as in older configs, still works).
	// ---- The settings family (see Uvi_ImGuiVR_Settings.h) --------------------
	//
	// Other mods whose settings windows link with ours: each gets a button in
	// our window, and if one also uses the shared gesture, we take the main
	// hand and leave it the off hand.
	inline constexpr const char* kFamilyLabel = "Head-Locked HUD";

	struct FamilyMember
	{
		std::string   id;      // its SKSE plugin name
		std::string   label;   // its button
		std::uint32_t gestureHand = UviImGuiVRSettings::kGestureNone;
		std::string   parent;  // the member it adds to; empty for a top-level mod
	};
	std::mutex                g_familyMutex;
	std::vector<FamilyMember> g_family;  // guarded by g_familyMutex; kept sorted by label
	std::atomic<bool>         g_openRequested{ false };  // another member asked us to open

	std::vector<FamilyMember> Family()
	{
		std::scoped_lock lk{ g_familyMutex };
		return g_family;
	}

	// Our settings gesture's hand: either (0) on our own, the main hand (2)
	// when another member also uses the gesture.
	int SettingsGestureHand()
	{
		std::scoped_lock lk{ g_familyMutex };
		const bool shared = std::any_of(g_family.begin(), g_family.end(),
			[](const FamilyMember& m) { return m.gestureHand != UviImGuiVRSettings::kGestureNone; });
		return shared ? 2 : 0;
	}

	// The buttons for our settings window, in order: our parents (none: the
	// HUD is top-level), then our children (mods that add to the HUD), then
	// our siblings (none, for the same reason), then every other top-level
	// mod. Each group is sorted by label. Other mods'
	// children are offered from their own parent's menu instead.
	std::vector<FamilyMember> FamilyButtons()
	{
		const auto        all = Family();  // already sorted by label
		const std::string self(Plugin::NAME);
		std::vector<FamilyMember> out;
		auto add = [&](const FamilyMember& a_m) {
			if (a_m.id != self && std::none_of(out.begin(), out.end(), [&](const FamilyMember& o) { return o.id == a_m.id; })) {
				out.push_back(a_m);
			}
		};
		// a. Parents (the HUD has none, but this keeps the rule complete).
		const std::string ourParent;
		std::vector<FamilyMember> parents;
		for (std::string p = ourParent; !p.empty() && parents.size() < 16;) {
			auto it = std::find_if(all.begin(), all.end(), [&](const FamilyMember& m) { return m.id == p; });
			if (it == all.end()) {
				break;
			}
			parents.push_back(*it);
			p = it->parent;
		}
		std::sort(parents.begin(), parents.end(), [](const FamilyMember& a, const FamilyMember& b) { return a.label < b.label; });
		for (const auto& m : parents) {
			add(m);
		}
		// b. Children.
		for (const auto& m : all) {
			if (m.parent == self) {
				add(m);
			}
		}
		// c. Siblings: other members that add to the same mod we do.
		if (!ourParent.empty()) {
			for (const auto& m : all) {
				if (m.parent == ourParent) {
					add(m);
				}
			}
		}
		// d. Top-level mods.
		for (const auto& m : all) {
			if (m.parent.empty()) {
				add(m);
			}
		}
		return out;
	}

	void SendFamilyAnnounce(const char* a_to, bool a_reply)
	{
		UviImGuiVRSettings::Announce a{};
		strncpy_s(a.id, std::string(Plugin::NAME).c_str(), _TRUNCATE);
		strncpy_s(a.label, kFamilyLabel, _TRUNCATE);
		a.gestureHand = UviImGuiVRSettings::kGestureMainHand;
		a.reply = a_reply;
		SKSE::GetMessagingInterface()->Dispatch(UviImGuiVRSettings::kAnnounce, &a, sizeof(a), a_to);
	}

	void OpenFamilyMember(const std::string& a_id)
	{
		UviImGuiVRSettings::OpenSettings o{};
		strncpy_s(o.from, std::string(Plugin::NAME).c_str(), _TRUNCATE);
		if (!SKSE::GetMessagingInterface()->Dispatch(UviImGuiVRSettings::kOpenSettings, &o, sizeof(o), a_id.c_str())) {
			logger::warn("Settings family: couldn't reach {}", a_id);
		}
	}

	enum ShowWhen : std::uint32_t
	{
		kShowInCombat = 1 << 0,
		kShowOutOfCombat = 1 << 1,
		kShowWeaponDrawn = 1 << 2,
		kShowWeaponSheathed = 1 << 3,
		kShowButtonHeld = 1 << 4,
		kShowPalmUp = 1 << 5,  // a hand held palm up (like VRIK's compass gesture)
	};

	struct ShowSpec
	{
		bool          hidden = false;
		std::uint32_t when = 0;                                // ShowWhen flags
		std::vector<std::pair<std::string, bool>> conditions;  // other mods' conditions: id, and "while not"

		bool Always() const { return !hidden && when == 0 && conditions.empty(); }

		// A pair of opposites (in and out of combat, say) covers every case,
		// so it's the same as always: cleared, and saved as "always".
		void Normalize()
		{
			bool always = (when & kShowInCombat && when & kShowOutOfCombat) ||
			              (when & kShowWeaponDrawn && when & kShowWeaponSheathed);
			for (const auto& [id, invert] : conditions) {
				for (const auto& [id2, invert2] : conditions) {
					always = always || (id == id2 && invert != invert2);
				}
			}
			if (always) {
				when = 0;
				conditions.clear();
			}
		}
	};

	// Elements the plugin draws itself, rather than copying from the HUD.
	constexpr std::string_view kShoutMeterPath = "@shoutMeter";
	constexpr std::string_view kCrosshairPath = "@crosshair";
	constexpr std::string_view kBreathMeterPath = "@breathMeter";
	// Meters other mods add: "@meter:<id>", driven by a Papyrus script, an
	// SKSE plugin, or a game value named in the config (see the default
	// config's notes).
	constexpr std::string_view kCustomMeterPrefix = "@meter:";
	bool IsCustomMeter(const std::string& a_path) { return a_path.rfind(kCustomMeterPrefix, 0) == 0; }
	std::string CustomMeterId(const std::string& a_path) { return a_path.substr(kCustomMeterPrefix.size()); }
	bool IsMeterElement(const std::string& a_path)
	{
		return a_path == kShoutMeterPath || a_path == kBreathMeterPath || IsCustomMeter(a_path);
	}
	bool IsDrawnElement(const std::string& a_path) { return !a_path.empty() && a_path[0] == '@'; }

	constexpr std::size_t kPlaneCount = 2;  // 0 = main, 1 = second

	struct ElementConfig
	{
		std::string           path;     // relative to HUDMovieBaseInstance
		ShowSpec              show;
		std::size_t           plane = 0;
		std::optional<double> x, y;     // center position (fixed-size elements)
		std::optional<double> dx, dy;   // offset from the vanilla spot (text elements)
		// Copied elements: size relative to vanilla (1 = vanilla). Elements
		// the plugin draws: size as fractions of the plane.
		double                width = 1.0;
		double                height = 1.0;
		double                opacity = 1.0;
		std::string           measure;  // optional: element whose box is used instead
		std::array<double, 4> crop{};   // trimmed off left, top, right, bottom (HUD fractions)
		std::string           label;    // optional name shown in the settings window
		bool                  flipX = false;  // mirror left-right
		bool                  flipY = false;  // mirror top-bottom
		int                   rotation = 0;   // quarter turns clockwise (0 to 3)
		bool                  fadeWhenFull = false;  // health, magicka, stamina: fade out once full
		int                   button = 1;     // for "button": a controller button (1 = B / Y)
		int                   hand = 0;       // for "button": 0 either hand, 1 off hand, 2 main hand
		int                   palmHand = 0;   // for "palmUp": the same

		// Elements the plugin draws.
		int                   style = 0;      // shout meter: 0 vanilla-style, 1 simple; crosshair: 0 star, 1 circle
		std::array<float, 3>  color{ 0.55f, 0.78f, 1.0f };  // shout meter
		float                 fadeInSeconds = 1.0f;          // shout meter

		// Custom meters ("@meter:<id>").
		std::optional<std::array<float, 3>> frameColor;  // the frame's light lines (default: vanilla gray)
		std::vector<std::pair<float, std::array<float, 3>>> colorStops;  // fill color from each level up (0 to 1)
		int                   ticks = 0;     // divisions marked on the bar (4 = marks at each quarter)
		int                   fillFrom = 0;  // 0 from the left, 1 from the right, 2 from the middle out
		// A game value to show, for meters defined only in config files:
		// "global" (a GlobalVariable), "actorValue" (the player's, as a
		// fraction of its maximum) or "questStage"; empty when a script or
		// plugin sets the value instead.
		std::string           sourceType;
		std::string           sourceForm;    // "Plugin.esp|0x800" for global/questStage; the name for actorValue
		double                sourceMin = 0.0, sourceMax = 1.0;  // mapped to empty and full

		// Found automatically in the HUD movie (added by another mod) and not
		// changed yet. Such elements aren't saved; they're found again each
		// time the game runs.
		bool                  detected = false;

		// For "widget:name" elements: where that widget currently is in the
		// HUD movie, found at runtime (empty when it isn't there: the mod
		// isn't installed, or hasn't added it yet). Not saved.
		std::string           moviePath;
	};

	// Mod widgets are identified by the file they were loaded from, as
	// "widget:filename", because their place in the movie (SkyUI numbers its
	// widgets in load order) changes with which other widgets are installed.
	constexpr std::string_view kWidgetPrefix = "widget:";
	bool IsWidgetElement(const std::string& a_path) { return a_path.rfind(kWidgetPrefix, 0) == 0; }
	// An element as the plugin first finds it while playing (a mod's widget,
	// or a custom meter a script or plugin set), before anyone changes it.
	ElementConfig FreshWidgetElement(const std::string& a_path, const std::string& a_moviePath)
	{
		ElementConfig el;
		el.path = a_path;
		el.moviePath = a_moviePath;
		el.detected = true;
		return el;
	}
	ElementConfig FreshMeterElement(const std::string& a_path)
	{
		ElementConfig el;
		el.path = a_path;
		el.x = 0.5;
		el.y = 0.8;
		el.width = 0.415;
		el.height = 0.023;
		el.color = { 0.75f, 0.75f, 0.75f };
		el.detected = true;
		return el;
	}

	bool IsModElement(const std::string& a_path)
	{
		return IsWidgetElement(a_path) || a_path.rfind("_root.", 0) == 0 || a_path == "@breathMeter" ||
		       a_path.rfind("@meter:", 0) == 0;
	}

	// Where to find an element in the HUD movie (empty if it isn't there).
	std::string ElementMoviePath(const ElementConfig& a_el)
	{
		return IsWidgetElement(a_el.path) ? a_el.moviePath : a_el.path;
	}

	// Controller buttons for the "button" show mode (ImGui VR Helper's ids).
	struct ButtonChoice
	{
		int         id;
		const char* key;
		const char* label;
	};
	constexpr std::array kButtons{
		ButtonChoice{ 0, "AX", "A / X" },
		ButtonChoice{ 1, "BY", "B / Y" },
		ButtonChoice{ 5, "grip", "Grip" },
		ButtonChoice{ 4, "trigger", "Trigger" },
		ButtonChoice{ 6, "stick", "Thumbstick click" },
	};

	// Friendly names for the vanilla HUD elements; Bethesda's instance names
	// aren't much help to players. Anything not listed here (an element a
	// mod adds, say) shows its "label" from the config, or else its path.
	constexpr std::array<std::pair<std::string_view, std::string_view>, 32> kElementNames{ {
		{ "@shoutMeter", "Shout meter (without compass)" },
		{ "@breathMeter", "Breath meter" },
		{ "@crosshair", "Crosshair" },
		{ "CompassShoutMeterHolder", "Compass (with shout meter)" },
		{ "CompassShoutMeterHolder.Compass", "Compass (direction strip)" },
		{ "CompassShoutMeterHolder.ShoutMeterInstance", "Shout cooldown meter" },
		{ "CompassShoutMeterHolder.ShoutWarningInstance", "Shout cooldown flash" },
		{ "QuestUpdateBaseInstance", "Quest updates and XP bar" },
		{ "MessagesBlock", "Notifications" },
		{ "TutorialLockInstance", "Tutorial hints (unused in VR)" },
		{ "StealthMeterInstance", "Sneak eye" },
		{ "SubtitleTextHolder", "Subtitles" },
		{ "Magica", "Magicka bar" },
		{ "Health", "Health bar" },
		{ "Stamina", "Stamina bar" },
		{ "BottomLeftLockInstance", "Left-hand enchantment charge" },
		{ "BottomRightLockInstance", "Right-hand enchantment charge" },
		{ "LocationLockBase", "Location name (entering an area)" },
		{ "ArrowInfoInstance", "Arrow count" },
		{ "FavorBackButtonBase", "Follower commands back button (unused in VR)" },
		{ "GrayBarInstance", "Item info divider (unused in VR)" },
		{ "Crosshair", "Vanilla crosshair (unreliable)" },
		{ "CrosshairSecondary", "Secondary crosshair" },
		{ "EnemyHealth_mc", "Enemy health bar" },
		{ "FloatingQuestMarkerInstance", "Floating quest marker" },
		{ "RolloverNameInstance", "Name of what you're looking at" },
		{ "RolloverInfoInstance", "Details of what you're looking at" },
		{ "ActivateButton_tf", "Activate prompt" },
		{ "WeightTranslated", "Item weight" },
		{ "ValueTranslated", "Item value" },
		{ "TopLeftRefInstance", "Layout marker (top left)" },
		{ "BottomRightRefInstance", "Layout marker (bottom right)" },
	} };

	std::string DisplayName(const std::string& a_path, const std::string& a_label = {})
	{
		if (!a_label.empty()) {
			return a_label;
		}
		if (a_path.rfind("widget:", 0) == 0) {
			return a_path.substr(7);  // the widget's file name
		}
		if (a_path.rfind("@meter:", 0) == 0) {
			const std::string id = a_path.substr(7);
			const auto        m = MeterValueOf(id);
			return m && !m->label.empty() ? m->label : id;  // the label its mod gave it
		}
		for (const auto& [path, name] : kElementNames) {
			if (path == a_path) {
				return std::string(name);
			}
		}
		return a_path;
	}

	struct PlaneConfig
	{
		float depthMeters = 0.0f;  // <= 0 keeps the helper's setting
		float coverage = 0.0f;     // <= 0 keeps the helper's setting
		float offsetX = 0.0f;      // shifts everything on the plane (fractions of it)
		float offsetY = 0.0f;
		float layoutScale = 1.0f;  // shrinks or grows the whole layout around the plane's center
	};

	// The info panel can also be trimmed down to just its subtitles panel
	// (the rest of the vanilla HUD hidden), with this value in the config.
	inline constexpr const char* kKeepSubtitles = "keepSubtitles";

	struct VanillaMesh
	{
		std::string node;  // node name, or "Parent/Child"
		bool        hide = false;
		std::string hideWhile;  // hide only while this condition is on (overrides "hide")
	};

	struct Config
	{
		std::vector<ElementConfig>          elements;
		std::array<PlaneConfig, kPlaneCount> planes{};
		std::vector<VanillaMesh>            vanillaMeshes;
		bool                                restoreVanillaNodeNames = true;  // undo HUD mods' renamed nodes
		bool                                hideInMenus = true;  // main menu, loading screens, pause menu
		float                               opacity = 1.0f;      // the whole HUD's (0.1 to 1), on top of each element's own
		bool                                moveModWidgets = true;  // move mod widgets off vanilla elements (while the vanilla panel is hidden)
		float                               keptSubtitleScale = 1.0f;   // the kept vanilla subtitles panel's size (0 to 2)
		float                               keptSubtitleOffset = 0.0f;  // ...and how far it's moved up (+) or down (-), in panel heights
		int                                 menuKey = VK_F10;    // settings window; 0 = no keyboard shortcut
		bool                                menuShift = true;    // ...with Shift held
		bool                                settingsGesture = true;  // four grip taps near the face open it
		std::string                         activeWhen;          // show the HUD only while this condition is on
	};

	// Bump this whenever the default config below changes, so existing
	// 00_default.json files are replaced with the new one.
	constexpr int kDefaultsVersion = 1;

	constexpr const char* kDefaultConfig = R"({
  // HMD HUD default config. Comments like this one are allowed.
  //
  // This file belongs to the mod: it's replaced whenever the mod's defaults
  // change, so don't edit it. Every .json file in this folder is loaded in
  // alphabetical order, and later files override earlier ones, so put your
  // changes in a later one (99_user.json, say) containing only what you
  // want to change: settings by name, elements by "path".
  "defaultsVersion": 1,
  //
  // The settings window (pick "HMD HUD settings" in ImGui VR Helper's
  // Shift+F4 menu, press Shift+F10, or hold both hands near your face and
  // press grip four times) saves its changes to 99_user.json in this folder.
  //
  // Opening the settings window. Shift+F10 ("menu" is the key's Windows
  // virtual-key code, 121 for F10, or 0 for no keyboard shortcut;
  // "menuShift": false for the key alone) and four grip taps with both
  // hands near your face ("settingsGesture"; false turns it off) both
  // toggle it. ImGui VR Helper's Shift+F4 menu always works too.
  "keys": { "menu": 121, "menuShift": true },
  "settingsGesture": true,

  // Other mods can add on/off states, such as "visorDown" from a helmet
  // visor mod (on: "Visor down", off: "Visor up"). A state's id means while
  // it's on, "whileNot:<id>" while it's off. "activeWhen" shows this whole
  // HUD only then (while it's hidden, the vanilla HUD meshes all show as the
  // game has them); elements can list "while:<id>" or "whileNot:<id>" in
  // their "show"; vanilla meshes can be set to "<id>" or "whileNot:<id>" to
  // hide them only then. A state whose mod isn't installed always counts as
  // applying, so nothing disappears without it.
  "activeWhen": "",

  // Two head-locked planes. "depthMeters" is how far away a plane feels
  // (0.2 to 5); "coverage" is how much of your view it fills (0.2 to 1.6,
  // above 1 over-fills). Distance doesn't change how big things look; only
  // coverage does. 0 keeps ImGui VR Helper's own setting. The second plane
  // is only drawn while an element assigned to it is showing.
  //
  // ImGui VR Helper always centers a plane on your headset's view; it can't
  // be moved. If the HUD looks off-center on your headset, make the plane
  // bigger than your view ("coverage" above 1), shrink the layout back down
  // with "layoutScale" (about 1 / coverage keeps the same size), and then
  // slide the layout with "offsetX" / "offsetY" (fractions of the plane:
  // 0.05 moves it 5% right or down). The bigger plane leaves room to slide.
  "planes": {
    "main":   { "depthMeters": 0,   "coverage": 0.6, "layoutScale": 1, "offsetX": 0, "offsetY": 0 },
    "second": { "depthMeters": 5.0, "coverage": 0.6, "layoutScale": 1, "offsetX": 0, "offsetY": 0 }
  },

  // Vanilla HUD meshes: true hides one, false leaves it as the game (or VRIK)
  // has it, and a state (see "activeWhen") hides it only while that side
  // of the state applies. The info panel can also be set to "keepSubtitles":
  // everything on it is hidden except the vanilla subtitles, which can then
  // be resized and moved with "keptSubtitles" below. Hiding a node hides everything under it. Paths go step by step
  // with "/": the first step is found anywhere, each later one is a direct
  // child. A step can list alternative names with "|" (VR HUD UI Reworked,
  // for one, renames the vanilla HUD meshes), or be "@node" or "@geometry"
  // for the first child that is a node or a mesh.
  "vanillaMeshes": {
    "UprightHmdNode/skyVR_HMD_info.nif|skyVR_HUD01/@geometry": "keepSubtitles",
    "UprightHmdNode/skyVR_HMD_info.nif|skyVR_HUD01/@node": false,
    "vr_enemyHealthBar.nif": false
  },

  // Some HUD mods (VR HUD UI Reworked, for one) rename the vanilla HUD
  // meshes' nodes, which stops VRIK finding the compass. true renames them
  // back to vanilla's names while the game runs; the files aren't touched.
  "restoreVanillaNodeNames": true,

  // The whole HUD's opacity (0.1 to 1). Each element's own "opacity"
  // applies on top of it.
  "opacity": 1,

  // Hide our HUD in the main menu, on loading screens, and in every menu
  // that pauses the game (inventory, magic, map, journal, skills and so on),
  // as vanilla does. It stays visible while the settings window is open, so
  // you can see what you're changing.
  "hideInMenus": true,

  // Mod widgets (SkyUI's and others) that sit on top of vanilla elements in
  // the HUD movie are moved to free space there, while this HUD is showing
  // and the vanilla info panel is hidden, and still drawn here where their
  // mod put them. false leaves them where they are.
  "moveModWidgets": true,

  // The vanilla subtitles, when the info panel is set to "keepSubtitles":
  // "scale" resizes them (0 to 2, around their own center) and "offset"
  // moves them up (+) or down (-), in subtitle-panel heights.
  "keptSubtitles": { "scale": 1.25, "offset": -2 },

  // HUD elements on our planes. Most are copied from the game's own HUD;
  // "@shoutMeter" and "@crosshair" are drawn by this mod. Each has a "path":
  // for vanilla elements, its name inside HUDMovieBaseInstance (the settings
  // window's debug button logs them all); for widgets other mods add, "widget:" and the file the
  // widget was loaded from (e.g. "widget:activeeffects"), which works
  // wherever the mod puts it and is skipped quietly when the mod isn't
  // installed; for anything else, its full path starting "_root.". Mod
  // elements are also found automatically and listed in the settings
  // window. Optionally:
  //   "show":     "always" (the default), "hidden", or a comma-separated
  //               list of situations, any of which shows it: "combat",
  //               "noncombat", "weaponDrawn", "weaponSheathed", "palmUp"
  //               (a hand held palm up, like VRIK's compass; "palmHand" is
  //               "both", "main" or "off"), "while:<id>" or "whileNot:<id>"
  //               (another mod's condition, such as a visor mod's), or
  //               "button" (while a controller
  //               button is held; set "button" to "AX", "BY", "grip",
  //               "trigger" or "stick", and "hand" to "both", "main" or
  //               "off" (main and off hand, which swap in left-handed mode))
  //   "plane":    "main" or "second"
  //   "dx", "dy": how far to move it from where vanilla puts it, as fractions
  //               of the plane (0.1 = a tenth of the way across). Measured
  //               from the element's fixed anchor point, so it never drifts,
  //               even when the element changes size. Use this one.
  //   "x", "y":   alternatively, where its center goes (0,0 = top-left).
  //               Only for things that never change size: anything that
  //               grows or shrinks (text, a draining enchantment meter)
  //               drifts with this. Drawn elements always use x and y.
  //   "width", "height": size. For copied elements, relative to vanilla
  //               (1 = vanilla), scaled around the anchor point. For drawn
  //               elements, fractions of the plane.
  //   "opacity":  0 to 1
  //   "measure":  use another element's box instead of this one's (the
  //               compass needs it: its scrolling strip is much wider than
  //               the part you see)
  //   "crop":     [left, top, right, bottom] trimmed off the element's box,
  //               for boxes bigger than their content
  //   "label":    the name shown in the settings window and edit mode
  //               (vanilla elements already have readable names)
  //   "flipX", "flipY": true mirrors the element left-right or top-bottom
  //               (bevelled meters look right below a bar when flipped)
  //   "rotate":   0, 90, 180 or 270: turns the element clockwise around its
  //               center (vertical bars, say), after any flipping
  //   "fadeWhenFull": health, magicka and stamina only: true fades the bar
  //               out faster than vanilla once it's full: after 1 second, over 1 second,
  //               and brings it back as soon as the stat drops
  //
  // Other mods can add their own meters: "@meter:<id>". A Papyrus script
  // sets the value with HeadLockedHUD.SetMeter("id", value) (0 empty, 1 full;
  // see HeadLockedHUD.psc), or an SKSE plugin with HMDHUD_API.h; the element
  // then appears in the settings window. A config file can also define a
  // meter that shows a game value directly, with no script:
  //   "source": { "type": "global", "form": "Plugin.esp|0x800", "min": 0, "max": 4 }
  // ("type" can also be "questStage", with a quest's form, or "actorValue",
  // with an actor value's name such as "Health"; "min" and "max" are the
  // values shown as empty and full). Their look: "style", "color" (the fill),
  // "frameColor" (the light lines, if not vanilla gray), "fillFrom" ("left",
  // "right" or "middle"), "ticks" (divisions marked: 4 marks the quarters),
  // and "colorStops", a list of { "from": level, "color": [r, g, b] } giving
  // the fill color from each level up.
  //
  // The breath meter ("@breathMeter") shows while you're underwater without
  // water breathing, filled from the left with the breath you have left,
  // flashing from 20% and while drowning. It takes the same "style",
  // "color" and "fadeInSeconds" settings as the shout meter.
  //
  // The shout meter fades in after you shout ("fadeInSeconds"), lit parts
  // receding from the middle toward the ends as the shout recovers, and
  // flashes if you try to shout too early. "style": "vanilla" or "simple";
  // "color": red, green, blue from 0 to 1. It's meant as an alternative to the compass
  // element, which has the vanilla shout meter: show one or the other.
  //
  // The crosshair is fixed to your view, for aiming shouts. "style": "star"
  // (like the game's) or "circle". Put it on the second plane at the
  // distance you aim at, and move it until it lines up with where your
  // shouts go.
  //
  // Where a smaller element overlaps a bigger one's box, it's cut out of the
  // bigger one automatically.
  //
  // The default layout, tuned on a Quest 3. It hides the vanilla info panel
  // (see "vanillaMeshes") and replaces it with these, placed around the
  // edges of your view. The compass is left to VRIK (or the vanilla compass
  // mesh), with our own shout meter where it would be.
  "elements": [
    { "path": "CompassShoutMeterHolder", "measure": "CompassShoutMeterHolder.ShoutWarningInstance",
      "show": "hidden", "dx": -0.02, "dy": 0.27, "width": 1.5, "height": 1.5, "opacity": 0.75 },
    { "path": "@shoutMeter", "x": 0.5, "y": 0.959, "width": 0.42, "height": 0.031,
      "style": "vanilla", "color": [0.5843, 0.7725, 0.9922], "fadeInSeconds": 1 },
    { "path": "@breathMeter", "x": 0.5, "y": 0.908, "width": 0.42, "height": 0.031,
      "style": "vanilla", "color": [0.25, 0.85, 0.85], "fadeInSeconds": 0.3 },
    { "path": "QuestUpdateBaseInstance", "dx": -0.21, "dy": 0.06 },
    { "path": "MessagesBlock",           "dx": 0.13,  "dy": 0.13 },

    { "path": "StealthMeterInstance",    "dx": -0.40, "dy": 0.817 },
    { "path": "SubtitleTextHolder",      "show": "hidden", "dx": 0.067, "dy": -0.086, "width": 0.95, "height": 0.95, "opacity": 0.7 },

    { "path": "Magica",                  "dy": 0.36,  "width": 1.2,  "height": 1.2, "fadeWhenFull": true },
    { "path": "Health",                  "dx": -0.032, "dy": 0.336, "width": 1.75, "height": 1.75, "fadeWhenFull": true },
    { "path": "Stamina",                 "dx": -0.048, "dy": 0.36, "width": 1.2,  "height": 1.2, "fadeWhenFull": true },
    { "path": "BottomLeftLockInstance",  "dy": 0.356, "width": 1.2,  "height": 1.2, "flipY": true },
    { "path": "BottomRightLockInstance", "dx": -0.053, "dy": 0.35, "width": 1.2,  "height": 1.2, "flipY": true },

    { "path": "LocationLockBase",        "dx": -0.04, "dy": -0.4 },
    { "path": "ArrowInfoInstance",       "dx": -0.05, "dy": -0.2,  "width": 1.1,  "height": 1.1 },

    // Off by default. Pick a show mode for it in the settings window (only
    // while a button is held suits aiming shouts).
    { "path": "@crosshair", "plane": "second", "show": "hidden", "style": "circle", "x": 0.5, "y": 0.35,
      "width": 0.023, "height": 0.023, "opacity": 0.3 },

    // SkyUI's active effects, if installed (skipped quietly otherwise).
    { "path": "widget:activeeffects", "dx": -0.13, "dy": -0.06, "opacity": 0.6,
      "show": "weaponDrawn,palmUp", "palmHand": "main" }
  ]
}
)";

	std::mutex g_configMutex;
	Config     g_config;      // guarded by g_configMutex
	Config     g_baseConfig;  // the config without the user file; guarded by g_configMutex

	// A read-only copy of g_config for the per-frame code. It's replaced
	// (never changed) whenever g_config changes, so each frame just takes a
	// reference to the current one instead of copying the whole config.
	std::shared_ptr<const Config> g_configSnapshot;  // guarded by g_configMutex

	// Call with g_configMutex held, after changing g_config.
	void PublishConfigLocked()
	{
		g_configSnapshot = std::make_shared<const Config>(g_config);
	}

	std::shared_ptr<const Config> ConfigSnapshot()
	{
		std::scoped_lock lk{ g_configMutex };
		if (!g_configSnapshot) {
			PublishConfigLocked();
		}
		return g_configSnapshot;
	}

	std::optional<double> OptNumber(const json& a_obj, const char* a_key)
	{
		if (a_obj.contains(a_key) && a_obj[a_key].is_number()) {
			return a_obj[a_key].get<double>();
		}
		return std::nullopt;
	}

	int ParseHand(const std::string& a_text)
	{
		// "left" and "right" are from an earlier version.
		return (a_text == "off" || a_text == "left") ? 1 : (a_text == "main" || a_text == "right") ? 2 : 0;
	}

	const char* HandName(int a_hand) { return a_hand == 1 ? "off" : a_hand == 2 ? "main" : "both"; }

	// Reads an element's "show" list. Single words from older configs work
	// as before, including "condition" with its "condition" and "invert".
	ShowSpec ParseShowSpec(const json& a_item)
	{
		ShowSpec    spec;
		std::string text = a_item.value("show", std::string("always"));
		std::size_t start = 0;
		while (start <= text.size()) {
			std::size_t comma = text.find(',', start);
			if (comma == std::string::npos) {
				comma = text.size();
			}
			std::string word = text.substr(start, comma - start);
			word.erase(0, word.find_first_not_of(' '));
			word.erase(word.find_last_not_of(' ') + 1);
			start = comma + 1;

			if (word.empty() || word == "always") {
				continue;
			} else if (word == "hidden") {
				spec.hidden = true;
			} else if (word == "combat") {
				spec.when |= kShowInCombat;
			} else if (word == "noncombat") {
				spec.when |= kShowOutOfCombat;
			} else if (word == "weaponDrawn") {
				spec.when |= kShowWeaponDrawn;
			} else if (word == "weaponSheathed") {
				spec.when |= kShowWeaponSheathed;
			} else if (word == "button") {
				spec.when |= kShowButtonHeld;
			} else if (word == "palmUp") {
				spec.when |= kShowPalmUp;
			} else if (word.rfind("while:", 0) == 0) {
				spec.conditions.emplace_back(word.substr(6), false);
			} else if (word.rfind("whileNot:", 0) == 0) {
				spec.conditions.emplace_back(word.substr(9), true);
			} else if (word == "condition") {  // older single-condition form
				const std::string id = a_item.value("condition", std::string{});
				if (!id.empty()) {
					spec.conditions.emplace_back(id, a_item.value("invert", false));
				}
			} else {
				logger::warn("Config: unknown \"show\" value \"{}\", ignored", word);
			}
		}
		spec.Normalize();
		return spec;
	}

	// The "show" list as saved.
	std::string ShowSpecString(const ShowSpec& a_spec)
	{
		if (a_spec.hidden) {
			return "hidden";
		}
		std::vector<std::string> words;
		const std::pair<ShowWhen, const char*> names[] = { { kShowInCombat, "combat" }, { kShowOutOfCombat, "noncombat" },
			{ kShowWeaponDrawn, "weaponDrawn" }, { kShowWeaponSheathed, "weaponSheathed" }, { kShowButtonHeld, "button" },
			{ kShowPalmUp, "palmUp" } };
		for (const auto& [flag, name] : names) {
			if (a_spec.when & flag) {
				words.emplace_back(name);
			}
		}
		for (const auto& [id, invert] : a_spec.conditions) {
			words.push_back((invert ? "whileNot:" : "while:") + id);
		}
		if (words.empty()) {
			return "always";
		}
		std::string out = words[0];
		for (std::size_t k = 1; k < words.size(); ++k) {
			out += "," + words[k];
		}
		return out;
	}

	// Builds the final config from the merged JSON of all files.
	Config ParseConfig(const json& j)
	{
		Config c;

		if (auto k = j.find("keys"); k != j.end() && k->is_object()) {
			c.menuKey = k->value("menu", c.menuKey);
			c.menuShift = k->value("menuShift", c.menuShift);
		}

		if (auto p = j.find("planes"); p != j.end() && p->is_object()) {
			const char* names[kPlaneCount] = { "main", "second" };
			for (std::size_t i = 0; i < kPlaneCount; ++i) {
				if (auto pl = p->find(names[i]); pl != p->end() && pl->is_object()) {
					c.planes[i].depthMeters = pl->value("depthMeters", 0.0f);
					c.planes[i].coverage = pl->value("coverage", 0.0f);
					c.planes[i].offsetX = pl->value("offsetX", 0.0f);
					c.planes[i].offsetY = pl->value("offsetY", 0.0f);
					c.planes[i].layoutScale = std::clamp(pl->value("layoutScale", 1.0f), 0.25f, 2.0f);
				}
			}
		}

		c.restoreVanillaNodeNames = j.value("restoreVanillaNodeNames", true);
		c.hideInMenus = j.value("hideInMenus", true);
		if (auto o = j.find("opacity"); o != j.end() && o->is_number()) {
			c.opacity = std::clamp(o->get<float>(), 0.1f, 1.0f);
		}
		c.moveModWidgets = j.value("moveModWidgets", true);
		if (auto ks = j.find("keptSubtitles"); ks != j.end() && ks->is_object()) {
			c.keptSubtitleScale = std::clamp(ks->value("scale", 1.0f), 0.0f, 2.0f);
			c.keptSubtitleOffset = std::clamp(ks->value("offset", 0.0f), -5.0f, 5.0f);
		}
		c.activeWhen = j.value("activeWhen", std::string{});
		if (!c.activeWhen.empty()) {
			const auto [id, off] = ParseStateRef(c.activeWhen);
			c.activeWhen = StateRef(id, off);
		}
		c.settingsGesture = j.value("settingsGesture", true);
		if (auto v = j.find("vanillaMeshes"); v != j.end() && v->is_object()) {
			// Older configs named the meshes in ways that break when a HUD mod
			// renames them; translate those to the current paths.
			auto migrate = [](const std::string& a_node) -> std::string {
				if (a_node == "skyVR_HMD_info.nif/skyVR_HUD01") {
					return "UprightHmdNode/skyVR_HMD_info.nif|skyVR_HUD01/@geometry";
				}
				if (a_node == "skyVR_HMD_Compass.nif") {
					return "UprightHmdNode/skyVR_HMD_info.nif|skyVR_HUD01/@node";
				}
				return a_node;
			};
			for (auto it = v->begin(); it != v->end(); ++it) {
				// true / false, or a condition id: hide only while it's on.
				if (it.value().is_string()) {
					const std::string node = migrate(it.key());
					c.vanillaMeshes.erase(std::remove_if(c.vanillaMeshes.begin(), c.vanillaMeshes.end(),
											  [&](const VanillaMesh& m) { return m.node == node; }),
						c.vanillaMeshes.end());
					c.vanillaMeshes.push_back({ node, false, it.value().get<std::string>() });
					continue;
				}
				if (!it.value().is_boolean()) {
					continue;
				}
				const std::string node = migrate(it.key());
				const bool        hide = it.value().get<bool>();
				// If both an old and a new name are present, hiding wins.
				auto existing = std::find_if(c.vanillaMeshes.begin(), c.vanillaMeshes.end(),
					[&](const VanillaMesh& m) { return m.node == node; });
				if (existing != c.vanillaMeshes.end()) {
					existing->hide = existing->hide || hide;
				} else {
					c.vanillaMeshes.push_back({ node, hide });
				}
			}
		}

		if (auto e = j.find("elements"); e != j.end() && e->is_array()) {
			for (const auto& item : *e) {
				ElementConfig el;
				el.path = item["path"].get<std::string>();
				el.show = ParseShowSpec(item);
				el.plane = item.value("plane", std::string("main")) == "second" ? 1 : 0;
				el.x = OptNumber(item, "x");
				el.y = OptNumber(item, "y");
				el.dx = OptNumber(item, "dx");
				el.dy = OptNumber(item, "dy");
				// "scale" (older configs) sets both width and height.
				const bool   drawn = IsDrawnElement(el.path);
				const bool   meter = IsMeterElement(el.path);
				const double defW = meter ? 0.415 : drawn ? 0.023 : 1.0;
				if (IsCustomMeter(el.path) && !OptNumber(item, "x")) {
					el.x = 0.5;  // new meters start in the middle, below the HUD's center
					el.y = 0.8;
				}
				const double defH = drawn ? 0.023 : 1.0;
				const double scale = OptNumber(item, "scale").value_or(-1.0);
				el.width = OptNumber(item, "width").value_or(scale > 0.0 ? scale : defW);
				el.height = OptNumber(item, "height").value_or(scale > 0.0 ? scale : defH);
				if (drawn && !el.x) {
					el.x = 0.5;  // drawn elements are always placed by their center
					el.y = 0.5;
				}
				if (auto b = item.find("button"); b != item.end() && b->is_string()) {
					for (const auto& choice : kButtons) {
						if (b->get<std::string>() == choice.key) {
							el.button = choice.id;
						}
					}
				}
				el.hand = ParseHand(item.value("hand", std::string("both")));
				// Older configs used "hand" for the palm too (only one show
				// option could be chosen then).
				el.palmHand = item.contains("palmHand") ? ParseHand(item.value("palmHand", std::string("both")))
				              : (el.show.when == kShowPalmUp ? el.hand : 0);
				const std::string style = item.value("style", std::string{});
				el.style = (style == "simple" || style == "circle") ? 1 : 0;
				if (el.path == kBreathMeterPath) {
					el.color = { 0.25f, 0.85f, 0.85f };  // aqua, unless the file says otherwise
				} else if (IsCustomMeter(el.path)) {
					el.color = { 0.75f, 0.75f, 0.75f };  // neutral, unless the file says otherwise
				}
				if (auto col = item.find("color"); col != item.end() && col->is_array() && col->size() == 3) {
					for (std::size_t k = 0; k < 3; ++k) {
						if ((*col)[k].is_number()) {
							el.color[k] = std::clamp((*col)[k].get<float>(), 0.0f, 1.0f);
						}
					}
				}
				el.fadeInSeconds = std::clamp(item.value("fadeInSeconds", el.fadeInSeconds), 0.0f, 5.0f);
				if (IsCustomMeter(el.path)) {
					auto color = [](const json& a_v, std::array<float, 3>& a_out) {
						if (!a_v.is_array() || a_v.size() != 3) {
							return false;
						}
						for (std::size_t k = 0; k < 3; ++k) {
							if (!a_v[k].is_number()) {
								return false;
							}
							a_out[k] = std::clamp(a_v[k].get<float>(), 0.0f, 1.0f);
						}
						return true;
					};
					if (auto fc = item.find("frameColor"); fc != item.end()) {
						std::array<float, 3> c{};
						if (color(*fc, c)) {
							el.frameColor = c;
						}
					}
					if (auto cs = item.find("colorStops"); cs != item.end() && cs->is_array()) {
						for (const auto& stop : *cs) {
							std::array<float, 3> c{};
							if (stop.is_object() && stop.contains("from") && stop["from"].is_number() &&
								stop.contains("color") && color(stop["color"], c)) {
								el.colorStops.emplace_back(std::clamp(stop["from"].get<float>(), 0.0f, 1.0f), c);
							}
						}
						std::sort(el.colorStops.begin(), el.colorStops.end(),
							[](const auto& a, const auto& b) { return a.first < b.first; });
					}
					el.ticks = std::clamp(item.value("ticks", 0), 0, 20);
					const std::string from = item.value("fillFrom", std::string("left"));
					el.fillFrom = from == "right" ? 1 : from == "middle" ? 2 : 0;
					if (auto s = item.find("source"); s != item.end() && s->is_object()) {
						el.sourceType = s->value("type", std::string{});
						el.sourceForm = s->value("form", std::string{});
						el.sourceMin = s->value("min", 0.0);
						el.sourceMax = s->value("max", 1.0);
					}
				}
				el.opacity = std::clamp(OptNumber(item, "opacity").value_or(1.0), 0.0, 1.0);
				el.measure = item.value("measure", std::string{});
				el.label = item.value("label", std::string{});
				el.flipX = item.value("flipX", false);
				el.flipY = item.value("flipY", false);
				el.fadeWhenFull = item.value("fadeWhenFull", false);
				{
					// "rotate": 0, 90, 180 or 270 (degrees clockwise).
					const int degrees = ((item.value("rotate", 0) % 360) + 360) % 360;
					el.rotation = (degrees + 45) / 90 % 4;
				}
				if (auto cr = item.find("crop"); cr != item.end() && cr->is_array() && cr->size() == 4) {
					for (std::size_t k = 0; k < 4; ++k) {
						if ((*cr)[k].is_number()) {
							el.crop[k] = (*cr)[k].get<double>();
						}
					}
				}
				if (el.x.has_value() != el.y.has_value()) {
					logger::warn("Config: {} has only one of x/y; ignoring them", el.path);
					el.x.reset();
					el.y.reset();
				}
				c.elements.push_back(std::move(el));
			}
		}
		return c;
	}

	// Earlier versions had the crosshair and shout meter as separate
	// sections; they're elements now. Converts those sections in a file into
	// element entries, so older user files keep their settings.
	void MigrateOldSections(json& a_file)
	{
		json added = json::array();
		if (auto ch = a_file.find("crosshair"); ch != a_file.end() && ch->is_object()) {
			json e = { { "path", std::string(kCrosshairPath) } };
			for (const char* key : { "show", "plane", "x", "y", "opacity" }) {
				if (ch->contains(key)) {
					e[key] = (*ch)[key];
				}
			}
			if (ch->contains("style")) {
				e["style"] = (*ch)["style"] == "circle" ? "circle" : "star";
			}
			if (ch->contains("size") && (*ch)["size"].is_number()) {
				// The old size was the star's radius; the circle sat at 1.08 of it.
				const double d = (*ch)["size"].get<double>() * 2.16;
				e["width"] = d;
				e["height"] = d;
			}
			added.push_back(std::move(e));
			a_file.erase("crosshair");
		}
		if (auto sm = a_file.find("shoutMeter"); sm != a_file.end() && sm->is_object()) {
			// Its old size and position came from the compass, so only its
			// look carries over.
			json e = { { "path", std::string(kShoutMeterPath) } };
			for (const char* key : { "opacity", "fadeInSeconds", "color", "style" }) {
				if (sm->contains(key)) {
					e[key] = (*sm)[key];
				}
			}
			if (sm->contains("enabled") && (*sm)["enabled"] == false) {
				e["show"] = "hidden";
			}
			added.push_back(std::move(e));
			a_file.erase("shoutMeter");
		}
		if (!added.empty()) {
			if (!a_file.contains("elements") || !a_file["elements"].is_array()) {
				a_file["elements"] = json::array();
			}
			for (auto& e : added) {
				a_file["elements"].push_back(std::move(e));
			}
			logger::info("Config: converted an older crosshair / shout meter section into elements");
		}
	}

	// Loads every .json file in the config folder in alphabetical order and
	// merges them. Writes the default file first if the folder is empty. If
	// any file fails to parse, the previous config stays in effect.
	void LoadConfig()
	{
		namespace fs = std::filesystem;
		std::error_code ec;
		fs::create_directories(kConfigDir, ec);

		std::vector<fs::path> files;
		for (const auto& entry : fs::directory_iterator(kConfigDir, ec)) {
			if (entry.is_regular_file() && entry.path().extension() == ".json") {
				files.push_back(entry.path());
			}
		}
		// The default file is the mod's own: it's written whenever it's
		// missing, and replaced whenever it came from an older version of
		// the mod (its "defaultsVersion" is lower), so new defaults always
		// arrive. Your own changes live in later files and are untouched.
		{
			const fs::path def = fs::path(kConfigDir) / kDefaultFile;
			int            existingVersion = -1;
			if (fs::exists(def, ec)) {
				try {
					std::ifstream in(def);
					const json    j = json::parse(in, nullptr, true, true);
					existingVersion = j.is_object() ? j.value("defaultsVersion", 0) : 0;
				} catch (const std::exception&) {
					existingVersion = 0;  // empty or unreadable: replace it
				}
				if (existingVersion == 0) {
					logger::warn("Config: {} is empty, broken or out of date; writing a fresh one", def.filename().string());
				}
			}
			if (existingVersion < kDefaultsVersion) {
				std::ofstream(def) << kDefaultConfig;
				logger::info("Config: {} {}", existingVersion < 0 ? "wrote" : "updated", def.string());
				if (std::find(files.begin(), files.end(), def) == files.end()) {
					files.push_back(def);
				}
			}
		}
		std::sort(files.begin(), files.end());

		json                     merged = json::object();
		std::vector<std::string> order;     // element paths, in first-seen order
		std::unordered_map<std::string, json> elements;

		// The config as it would be without the user file: the settings
		// window saves only what differs from this.
		std::optional<json> baseMerged;
		auto snapshot = [&]() {
			json m = merged;
			json list = json::array();
			for (const auto& path : order) {
				list.push_back(elements[path]);
			}
			m["elements"] = std::move(list);
			return m;
		};

		for (const auto& file : files) {
			if (file.filename() == kUserFile && !baseMerged) {
				baseMerged = snapshot();
			}
			// An empty or broken file is skipped (and logged), so it can never
			// take the rest of the config down with it.
			std::string text;
			{
				std::ifstream in(file, std::ios::binary);
				text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
			}
			if (text.find_first_not_of(" \t\r\n") == std::string::npos) {
				logger::warn("Config: {} is empty, skipped", file.filename().string());
				continue;
			}
			json j;
			try {
				// Comments allowed (last argument).
				j = json::parse(text, nullptr, true, true);
			} catch (const std::exception& e) {
				logger::error("Config: {} couldn't be read, skipped: {}", file.filename().string(), e.what());
				continue;
			}
			if (!j.is_object()) {
				logger::error("Config: {} isn't a JSON object, skipped", file.filename().string());
				continue;
			}

			MigrateOldSections(j);

			if (auto e = j.find("elements"); e != j.end()) {
				if (e->is_array()) {
					for (const auto& item : *e) {
						if (!item.is_object() || !item.contains("path") || !item["path"].is_string()) {
							logger::warn("Config: {}: skipping an element without a \"path\"",
								file.filename().string());
							continue;
						}
						const auto path = item["path"].get<std::string>();
						auto [it, inserted] = elements.try_emplace(path, json::object());
						if (inserted) {
							order.push_back(path);
						}
						it->second.merge_patch(item);
					}
				}
				j.erase("elements");
			}
			merged.merge_patch(j);
			logger::info("Config: loaded {}", file.filename().string());
		}

		if (!baseMerged) {
			baseMerged = snapshot();
		}
		merged = snapshot();

		Config c = ParseConfig(merged);
		Config base = ParseConfig(*baseMerged);
		std::scoped_lock lk{ g_configMutex };
		g_config = std::move(c);
		g_baseConfig = std::move(base);
		PublishConfigLocked();
		logger::info("Config: {} element(s) from {} file(s)", g_config.elements.size(), files.size());
	}

	// ---- Saving (the settings window writes the user file) ------------------

	// Numbers are saved with at most four decimal places, so a float's
	// rounding noise (0.6 stored as 0.60000002) never reaches the file.
	double Tidy(double a_value)
	{
		const double r = std::round(a_value * 10000.0) / 10000.0;
		return r == 0.0 ? 0.0 : r;  // no "-0.0"
	}

	// The config in the same JSON form the files use.
	json ToJson(const Config& c)
	{
		json j = json::object();
		j["keys"] = { { "menu", c.menuKey }, { "menuShift", c.menuShift } };
		j["settingsGesture"] = c.settingsGesture;
		j["activeWhen"] = c.activeWhen;
		const char* planeNames[kPlaneCount] = { "main", "second" };
		for (std::size_t i = 0; i < kPlaneCount; ++i) {
			j["planes"][planeNames[i]] = { { "depthMeters", Tidy(c.planes[i].depthMeters) },
				{ "coverage", Tidy(c.planes[i].coverage) }, { "offsetX", Tidy(c.planes[i].offsetX) },
				{ "offsetY", Tidy(c.planes[i].offsetY) }, { "layoutScale", Tidy(c.planes[i].layoutScale) } };
		}
		json meshes = json::object();
		for (const auto& m : c.vanillaMeshes) {
			if (!m.hideWhile.empty()) {
				meshes[m.node] = m.hideWhile;
			} else {
				meshes[m.node] = m.hide;
			}
		}
		j["vanillaMeshes"] = meshes;
		j["restoreVanillaNodeNames"] = c.restoreVanillaNodeNames;
		j["hideInMenus"] = c.hideInMenus;
		j["opacity"] = Tidy(c.opacity);
		j["moveModWidgets"] = c.moveModWidgets;
		j["keptSubtitles"] = { { "scale", Tidy(c.keptSubtitleScale) }, { "offset", Tidy(c.keptSubtitleOffset) } };

		json els = json::array();
		for (const auto& el : c.elements) {
			if (el.detected) {
				continue;  // found automatically and untouched: found again next time
			}
			json e = json::object();
			e["path"] = el.path;
			e["show"] = ShowSpecString(el.show);
			e["plane"] = el.plane == 1 ? "second" : "main";
			if (el.x && el.y) {
				e["x"] = Tidy(*el.x);
				e["y"] = Tidy(*el.y);
			}
			if (el.dx) {
				e["dx"] = Tidy(*el.dx);
			}
			if (el.dy) {
				e["dy"] = Tidy(*el.dy);
			}
			e["width"] = Tidy(el.width);
			e["height"] = Tidy(el.height);
			if (!el.show.hidden && (el.show.when & kShowButtonHeld)) {
				for (const auto& choice : kButtons) {
					if (choice.id == el.button) {
						e["button"] = choice.key;
					}
				}
				e["hand"] = HandName(el.hand);
			}
			if (!el.show.hidden && (el.show.when & kShowPalmUp)) {
				e["palmHand"] = HandName(el.palmHand);
			}
			if (IsMeterElement(el.path)) {
				e["style"] = el.style == 1 ? "simple" : "vanilla";
				e["color"] = { Tidy(el.color[0]), Tidy(el.color[1]), Tidy(el.color[2]) };
				e["fadeInSeconds"] = Tidy(el.fadeInSeconds);
				if (IsCustomMeter(el.path)) {
					if (el.frameColor) {
						e["frameColor"] = { Tidy((*el.frameColor)[0]), Tidy((*el.frameColor)[1]), Tidy((*el.frameColor)[2]) };
					}
					if (!el.colorStops.empty()) {
						json stops = json::array();
						for (const auto& [from, c] : el.colorStops) {
							stops.push_back({ { "from", Tidy(from) }, { "color", { Tidy(c[0]), Tidy(c[1]), Tidy(c[2]) } } });
						}
						e["colorStops"] = stops;
					}
					e["ticks"] = el.ticks;
					e["fillFrom"] = el.fillFrom == 1 ? "right" : el.fillFrom == 2 ? "middle" : "left";
					if (!el.sourceType.empty()) {
						e["source"] = { { "type", el.sourceType }, { "form", el.sourceForm }, { "min", Tidy(el.sourceMin) },
							{ "max", Tidy(el.sourceMax) } };
					}
				}
			} else if (el.path == kCrosshairPath) {
				e["style"] = el.style == 1 ? "circle" : "star";
			}
			e["opacity"] = Tidy(el.opacity);
			if (!el.measure.empty()) {
				e["measure"] = el.measure;
			}
			if (!el.label.empty()) {
				e["label"] = el.label;
			}
			if (el.rotation != 0) {
				e["rotate"] = el.rotation * 90;
			}
			if (el.fadeWhenFull) {
				e["fadeWhenFull"] = true;
			}
			if (el.flipX) {
				e["flipX"] = true;
			}
			if (el.flipY) {
				e["flipY"] = true;
			}
			if (el.crop != std::array<double, 4>{}) {
				e["crop"] = { Tidy(el.crop[0]), Tidy(el.crop[1]), Tidy(el.crop[2]), Tidy(el.crop[3]) };
			}
			els.push_back(std::move(e));
		}
		j["elements"] = std::move(els);
		return j;
	}

	// What has to be merged onto a_base to get a_cur: changed or new keys,
	// with null for removed ones (which is how the merge removes a key).
	json MergeDiff(const json& a_base, const json& a_cur)
	{
		json out = json::object();
		for (auto it = a_cur.begin(); it != a_cur.end(); ++it) {
			const auto& key = it.key();
			if (!a_base.contains(key)) {
				out[key] = it.value();
			} else if (it.value().is_object() && a_base[key].is_object()) {
				json d = MergeDiff(a_base[key], it.value());
				if (!d.empty()) {
					out[key] = std::move(d);
				}
			} else if (it.value() != a_base[key]) {
				out[key] = it.value();
			}
		}
		for (auto it = a_base.begin(); it != a_base.end(); ++it) {
			if (!a_cur.contains(it.key())) {
				out[it.key()] = nullptr;
			}
		}
		return out;
	}

	// The user file is written on a background thread: file operations under
	// Mod Organizer's virtual file system can be slow enough to stall a frame.
	// One writer at a time; a newer save replaces one still waiting, so the
	// newest text is always what ends up in the file.
	std::mutex                 g_writeLock;
	std::optional<std::string> g_pendingWrite;               // guarded by g_writeLock
	bool                       g_writerRunning = false;      // guarded by g_writeLock
	std::atomic<int>           g_userWrites{ 0 };            // saves not yet on disk (reloads wait for them)
	std::atomic<bool>          g_saveFailed{ false };        // a write failed (shown in the settings window)

	void WriteUserFileInBackground(std::string a_text)
	{
		++g_userWrites;
		std::scoped_lock lk{ g_writeLock };
		if (g_pendingWrite) {
			--g_userWrites;  // (replaces one that was waiting: that one won't be written)
		}
		g_pendingWrite = std::move(a_text);
		if (g_writerRunning) {
			return;  // the writer picks it up next
		}
		g_writerRunning = true;
		std::thread([]() {
			for (;;) {
				std::string text;
				{
					std::scoped_lock lk{ g_writeLock };
					if (!g_pendingWrite) {
						g_writerRunning = false;
						return;
					}
					text = std::move(*g_pendingWrite);
					g_pendingWrite.reset();
				}
				const auto started = std::chrono::steady_clock::now();
				const auto path = std::filesystem::path(kConfigDir) / kUserFile;
				{
					std::error_code ec;
					std::filesystem::create_directories(kConfigDir, ec);
					std::ofstream f(path, std::ios::trunc);
					f << text;
					f.close();
					if (!f) {
						logger::error("Settings: could not write {}", path.string());
						g_saveFailed = true;
					} else {
						logger::info("Settings: saved {} ({:.0f} ms)", path.string(),
							std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
					}
				}
				--g_userWrites;
			}
		}).detach();
	}

	// Writes the user file: only what differs from the other files, so
	// later changes to the default file (a mod update, say) still come
	// through for everything you haven't changed yourself.
	bool SaveUserConfig(const Config& a_current, const Config& a_base)
	{
		json cur = ToJson(a_current);
		json base = ToJson(a_base);

		json elementsOut = json::array();
		std::unordered_map<std::string, json> baseElements;
		for (const auto& e : base["elements"]) {
			baseElements[e["path"].get<std::string>()] = e;
		}
		for (const auto& e : cur["elements"]) {
			const auto path = e["path"].get<std::string>();
			auto       it = baseElements.find(path);
			json       d = MergeDiff(it != baseElements.end() ? it->second : json::object(), e);
			d.erase("path");
			if (!d.empty()) {
				d["path"] = path;
				elementsOut.push_back(std::move(d));
			}
		}
		cur.erase("elements");
		base.erase("elements");

		json out = MergeDiff(base, cur);
		if (!elementsOut.empty()) {
			out["elements"] = std::move(elementsOut);
		}

		WriteUserFileInBackground(out.dump(2) + '\n');
		return true;
	}

	// ---- Reading the HUD movie (runs on the UI thread, read-only) -----------

	struct Rect
	{
		double left = 0.0, top = 0.0, right = 0.0, bottom = 0.0;
	};

	// One piece of the HUD texture to copy onto the panel: where to take it
	// from and where to put it, both as fractions.
	struct Piece
	{
		Rect        src;
		Rect        dst;
		std::vector<Rect> parts;      // pieces of src actually drawn (overlaps cut out)
		std::size_t index = 0;        // position in the config's element list
		std::size_t plane = 0;
		float       opacity = 1.0f;
		bool        flipX = false;
		bool        flipY = false;
		int         rotation = 0;  // quarter turns clockwise, around the piece's center
		bool        drawn = false;  // drawn by the plugin (shout meter, crosshair), not copied
		bool        hasAnchor = false;  // the element's anchor point, for converting position modes
		double      ax = 0.0, ay = 0.0;
		bool        showing = false;  // false: only its outline is drawn, in edit mode
	};

	// Edit mode shows outlines around every element, including ones the game
	// is hiding at the moment, so the layout can be seen as a whole.
	std::atomic<bool>        g_editMode{ false };
	std::atomic<std::size_t> g_selected{ 0 };
	std::atomic<bool>        g_layoutChanged{ false };  // set when the config is reloaded

	std::mutex         g_piecesMutex;
	std::vector<Piece> g_pieces;  // written on the UI thread, drawn on the render thread

	// What the render thread needs to draw our shout meter this frame.
	struct ShoutMeterState
	{
		float fraction = 0.0f;   // remaining cooldown, 1 = just shouted, 0 = ready
		float alpha = 0.0f;      // fade in / out
		bool  flashing = false;  // tried to shout too early
		bool  empty = false;     // breath meter: out of breath, so the frame flashes instead
	};
	ShoutMeterState g_shoutMeter;  // guarded by g_piecesMutex
	ShoutMeterState g_breathMeter;  // same shape: fraction = breath left, flashing = nearly out; guarded by g_piecesMutex
	std::unordered_map<std::string, ShoutMeterState> g_customMeters;  // by element path; guarded by g_piecesMutex

	double Number(const RE::GFxValue& a_obj, const char* a_member)
	{
		RE::GFxValue v;
		if (a_obj.GetMember(a_member, &v) && v.IsNumber()) {
			return v.GetNumber();
		}
		return 0.0;
	}

	// The clip's bounds in stage coordinates. Empty clips report huge
	// placeholder values, which are rejected.
	bool GetStageBounds(RE::GFxValue& a_clip, const RE::GFxValue& a_root, Rect& a_out)
	{
		RE::GFxValue result;
		if (!a_clip.Invoke("getBounds", &result, &a_root, 1) || !result.IsObject()) {
			return false;
		}
		a_out.left = Number(result, "xMin");
		a_out.right = Number(result, "xMax");
		a_out.top = Number(result, "yMin");
		a_out.bottom = Number(result, "yMax");
		return std::abs(a_out.left) < 1.0e6 && a_out.right > a_out.left && a_out.bottom > a_out.top;
	}

	// The clip's own origin (its registration point) in stage coordinates.
	// It doesn't depend on what the clip currently shows, which is what keeps
	// text elements in a consistent place.
	// a_reuse, if given, is a point object to reuse instead of creating a new
	// one in the movie for each call.
	bool GetStageAnchor(RE::GFxMovieView* a_movie, RE::GFxValue& a_clip, double& a_x, double& a_y,
		RE::GFxValue* a_reuse = nullptr)
	{
		RE::GFxValue  local;
		RE::GFxValue& pt = a_reuse ? *a_reuse : local;
		if (!pt.IsObject()) {
			a_movie->CreateObject(&pt);
		}
		pt.SetMember("x", RE::GFxValue(0.0));
		pt.SetMember("y", RE::GFxValue(0.0));
		RE::GFxValue ignored;
		if (!a_clip.Invoke("localToGlobal", &ignored, &pt, 1)) {
			return false;
		}
		a_x = Number(pt, "x");
		a_y = Number(pt, "y");
		return true;
	}

	// ---- Palm-up detection ---------------------------------------------------
	//
	// Like VRIK's compass gesture: a hand held palm up. Read from the game's
	// VR controller nodes. In a controller's own axes, X points to the right
	// of the hand, so the right palm faces along -X and the left along +X; a
	// palm faces up when that direction points up in the world (Z). To stop
	// it flickering, a palm has to be clearly up (over 0.75) to count, and
	// clearly not (under 0.55) to stop counting.
	struct PalmState
	{
		bool  up = false;
		float upness = 0.0f;  // how directly the palm faces up, -1 to 1 (for the debug dump)
	};
	std::array<PalmState, 2> g_palms{};  // 0 = left hand, 1 = right hand (physical); UI thread only
	bool                     g_leftHanded = false;  // the game's left-handed mode, checked every second or so

	bool LeftHandedMode()
	{
		for (auto* setting : { RE::INIPrefSettingCollection::GetSingleton() ? RE::INIPrefSettingCollection::GetSingleton()->GetSetting("bLeftHandedMode:VRInput") : nullptr,
				 RE::INISettingCollection::GetSingleton() ? RE::INISettingCollection::GetSingleton()->GetSetting("bLeftHandedMode:VRInput") : nullptr }) {
			if (setting) {
				return setting->GetBool();
			}
		}
		return false;
	}

	void UpdatePalms()
	{
		static int framesUntilCheck = 0;
		if (--framesUntilCheck <= 0) {
			framesUntilCheck = 90;
			g_leftHanded = LeftHandedMode();  // looked up by name, so not every frame
		}
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* vr = player ? player->GetVRNodeData() : nullptr;
		if (!vr) {
			return;
		}
		const RE::NiNode* wands[2] = { vr->LeftWandNode.get(), vr->RightWandNode.get() };
		for (std::size_t h = 0; h < 2; ++h) {
			if (!wands[h]) {
				g_palms[h] = {};
				continue;
			}
			// The world direction of the controller's X axis is the first
			// column of its rotation; its Z part is how much it points up.
			const float xUp = wands[h]->world.rotate.entry[2][0];
			const float upness = h == 0 ? xUp : -xUp;
			auto&       palm = g_palms[h];
			palm.upness = upness;
			palm.up = palm.up ? upness > 0.55f : upness > 0.75f;
		}
	}

	// a_hand: 0 either, 1 off hand, 2 main hand.
	bool IsPalmUp(int a_hand)
	{
		const std::size_t mainHand = g_leftHanded ? 0 : 1;
		const bool        mainUp = g_palms[mainHand].up;
		const bool        offUp = g_palms[1 - mainHand].up;
		return a_hand == 1 ? offUp : a_hand == 2 ? mainUp : (mainUp || offUp);
	}

	// Whether a mod's object actually draws something. Mods often leave a
	// disabled widget in the HUD, visible at its top level but hidden or
	// fully transparent deeper down; such an object mustn't cut holes in
	// vanilla elements. An object draws if it's visible, not transparent,
	// has a box, and (if it has named parts) at least one of those draws.
	bool DrawsSomething(RE::GFxValue& a_obj, const RE::GFxValue& a_root, int a_depth = 4)
	{
		RE::GFxValue vis;
		if (a_obj.GetMember("_visible", &vis) && vis.IsBool() && !vis.GetBool()) {
			return false;
		}
		RE::GFxValue alpha;
		if (a_obj.GetMember("_alpha", &alpha) && alpha.IsNumber() && alpha.GetNumber() <= 0.0) {
			return false;
		}
		Rect b;
		if (!GetStageBounds(a_obj, a_root, b) || b.right <= b.left || b.bottom <= b.top) {
			return false;
		}
		if (a_depth <= 0) {
			return true;
		}
		std::vector<RE::GFxValue> children;
		a_obj.VisitMembers([&](const char* a_name, const RE::GFxValue& a_v) {
			if (a_name && a_v.IsDisplayObject()) {
				children.push_back(a_v);
			}
		});
		if (children.empty()) {
			return true;
		}
		for (auto& c : children) {
			if (DrawsSomething(c, a_root, a_depth - 1)) {
				return true;
			}
		}
		return false;
	}

	// How many stage pixels one unit of a clip's parent covers, sideways and
	// down: for moving a clip by a given distance on the stage.
	bool ParentStageScale(RE::GFxMovieView* a_movie, RE::GFxValue& a_clip, double& a_sx, double& a_sy)
	{
		RE::GFxValue parent;
		if (!a_clip.GetMember("_parent", &parent) || !parent.IsDisplayObject()) {
			return false;
		}
		double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
		RE::GFxValue p0, p1, ignored;
		a_movie->CreateObject(&p0);
		a_movie->CreateObject(&p1);
		p0.SetMember("x", RE::GFxValue(0.0));
		p0.SetMember("y", RE::GFxValue(0.0));
		p1.SetMember("x", RE::GFxValue(100.0));
		p1.SetMember("y", RE::GFxValue(100.0));
		if (!parent.Invoke("localToGlobal", &ignored, &p0, 1) || !parent.Invoke("localToGlobal", &ignored, &p1, 1)) {
			return false;
		}
		x0 = Number(p0, "x");
		y0 = Number(p0, "y");
		x1 = Number(p1, "x");
		y1 = Number(p1, "y");
		a_sx = (x1 - x0) / 100.0;
		a_sy = (y1 - y0) / 100.0;
		return std::abs(a_sx) > 1e-6 && std::abs(a_sy) > 1e-6;
	}

	// ---- Moving mod widgets out of the vanilla elements' way ------------------
	//
	// Every HUD element, vanilla or added by a mod, is drawn into the same
	// texture, so a mod widget placed on top of a vanilla element (most SkyUI
	// widgets weren't made for the VR HUD's layout) mixes their pixels. While
	// our HUD is showing and the vanilla info panel is hidden (so nothing
	// shows the HUD movie as it is), such a widget is moved to a free part of
	// the HUD movie, and our HUD still draws it where its mod put it. As soon
	// as that's no longer the case, every widget goes back.
	struct Relocation
	{
		RE::GFxValue clip;
		double       origX = 0.0, origY = 0.0;        // where its mod had it (_x, _y, in its parent's units)
		double       appliedX = 0.0, appliedY = 0.0;  // where we put it
		double       dx = 0.0, dy = 0.0;              // the move, in HUD fractions
		Rect         spot;                            // where it now sits, in HUD fractions (kept free for it)
		int          externalMoves = 0;               // times something else moved it, recently
		std::chrono::steady_clock::time_point firstExternalMove;
	};
	std::unordered_map<std::string, Relocation> g_relocations;  // by movie path; UI work only
	// Widgets that keep repositioning themselves (SkyUI's active effects
	// widget re-aligns itself as effects come and go), or that didn't end up
	// where we moved them: never moved again this session, since moving them
	// would fight their own layout.
	std::unordered_set<std::string> g_selfPositioned;  // UI work only
	std::atomic<bool>                           g_infoPanelHidden{ false };

	void RestoreRelocations()
	{
		for (auto& [path, r] : g_relocations) {
			r.clip.SetMember("_x", RE::GFxValue(r.origX));
			r.clip.SetMember("_y", RE::GFxValue(r.origY));
		}
		if (!g_relocations.empty()) {
			logger::info("Moved {} mod widget(s) back where their mods put them", g_relocations.size());
		}
		g_relocations.clear();
	}

	// The relocation offset for a movie path, in HUD fractions (0 if not moved).
	bool RelocationOf(const std::string& a_moviePath, double& a_dx, double& a_dy)
	{
		auto it = g_relocations.find(a_moviePath);
		if (it == g_relocations.end()) {
			return false;
		}
		a_dx = it->second.dx;
		a_dy = it->second.dy;
		return true;
	}

	// Display objects in the HUD movie outside the vanilla HUD: the children
	// of _root other than HUDMovieBaseInstance, and their children. This is
	// where other mods put things they add to the HUD (SkyUI's widgets, an
	// active effects display, needs meters...). Paths are "_root.Name" and
	// "_root.Name.Child".
	std::vector<std::pair<std::string, RE::GFxValue>> FindOtherHudObjects(const RE::GFxValue& a_root)
	{
		std::vector<std::pair<std::string, RE::GFxValue>> found;
		std::vector<std::pair<std::string, RE::GFxValue>> top;
		a_root.VisitMembers([&](const char* a_name, const RE::GFxValue& a_value) {
			if (a_name && a_value.IsDisplayObject() && std::string_view(a_name) != "HUDMovieBaseInstance") {
				top.emplace_back(std::string("_root.") + a_name, a_value);
			}
		});
		for (auto& [path, value] : top) {
			found.emplace_back(path, value);
			value.VisitMembers([&](const char* a_name, const RE::GFxValue& a_child) {
				if (a_name && a_child.IsDisplayObject()) {
					found.emplace_back(path + "." + a_name, a_child);
				}
			});
		}
		return found;
	}

	// The mod-added HUD elements: for each top-level object outside the
	// vanilla HUD, its children if it has any (a container of widgets, like
	// SkyUI's), otherwise the object itself. Widgets loaded from a file are
	// identified as "widget:filename"; anything else by its movie path.
	struct ModElement
	{
		std::string id;         // what an element's "path" says: "widget:name" or "_root.X.Y"
		std::string moviePath;  // where it is in the movie right now
	};

	// Walks the HUD movie's objects outside the vanilla HUD once, giving both
	// the mod elements and (if a_objects is given) every object found, top
	// level and children, for the cut-outs.
	std::vector<ModElement> FindModElements(const RE::GFxValue& a_root,
		std::vector<std::pair<std::string, RE::GFxValue>>* a_objects = nullptr)
	{
		// The file a clip was loaded from, without folders or ".swf"; empty
		// if it wasn't loaded from its own file.
		auto fileOf = [](RE::GFxValue& a_clip) -> std::string {
			RE::GFxValue url;
			if (!a_clip.GetMember("_url", &url) || !url.IsString() || !url.GetString()) {
				return {};
			}
			// URLs can be encoded ("vr%5fhmd%5finfo.swf"): decode %xx first.
			std::string u;
			for (const char* s = url.GetString(); *s; ++s) {
				if (s[0] == '%' && std::isxdigit(static_cast<unsigned char>(s[1])) && std::isxdigit(static_cast<unsigned char>(s[2]))) {
					u.push_back(static_cast<char>(std::stoi(std::string(s + 1, 2), nullptr, 16)));
					s += 2;
				} else {
					u.push_back(*s);
				}
			}
			if (const auto slash = u.find_last_of("/\\"); slash != std::string::npos) {
				u = u.substr(slash + 1);
			}
			const auto dot = u.rfind('.');
			if (dot == std::string::npos || u.substr(dot) != ".swf") {
				return {};
			}
			u = u.substr(0, dot);
			std::transform(u.begin(), u.end(), u.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			if (u == "vr_hmd_info" || u == "hudmenu") {
				return {};  // the HUD itself
			}
			return u;
		};

		std::vector<ModElement>                            found;
		std::unordered_map<std::string, int>               fileCount;
		std::vector<std::pair<std::string, RE::GFxValue>> top;
		a_root.VisitMembers([&](const char* a_name, const RE::GFxValue& a_value) {
			if (a_name && a_value.IsDisplayObject() && std::string_view(a_name) != "HUDMovieBaseInstance") {
				top.emplace_back(a_name, a_value);
			}
		});
		// A widget's file: from its own clip, or (when that reports the HUD's
		// own file, as SkyUI's widget holders sometimes do) from a clip one
		// level inside it, where the widget was loaded.
		auto widgetFileOf = [&](RE::GFxValue& a_clip) -> std::string {
			std::string file = fileOf(a_clip);
			if (file.empty()) {
				a_clip.VisitMembers([&](const char* a_name, const RE::GFxValue& a_v) {
					if (file.empty() && a_name && a_v.IsDisplayObject()) {
						RE::GFxValue child = a_v;
						file = fileOf(child);
					}
				});
			}
			return file;
		};
		auto add = [&](const std::string& a_moviePath, RE::GFxValue& a_clip) {
			const std::string file = widgetFileOf(a_clip);
			if (file.empty()) {
				found.push_back({ a_moviePath, a_moviePath });
				return;
			}
			// Two widgets from the same file get "name", "name#2", ...
			const int n = ++fileCount[file];
			found.push_back({ std::string(kWidgetPrefix) + file + (n > 1 ? "#" + std::to_string(n) : ""), a_moviePath });
		};
		if (a_objects) {
			a_objects->clear();
		}
		for (auto& [name, value] : top) {
			std::vector<std::pair<std::string, RE::GFxValue>> children;
			value.VisitMembers([&](const char* a_child, const RE::GFxValue& a_v) {
				if (a_child && a_v.IsDisplayObject()) {
					children.emplace_back(a_child, a_v);
				}
			});
			if (a_objects) {
				a_objects->emplace_back("_root." + name, value);
				for (auto& [child, v] : children) {
					a_objects->emplace_back("_root." + name + "." + child, v);
				}
			}
			if (children.empty()) {
				add("_root." + name, value);
			} else {
				for (auto& [child, v] : children) {
					add("_root." + name + "." + child, v);
				}
			}
		}
		return found;
	}

	// Every child of HUDMovieBaseInstance found in the SWF, for the debug dump.
	constexpr std::array kKnownElements{
		"TutorialLockInstance", "LocationLockBase", "CompassShoutMeterHolder",
		"CompassShoutMeterHolder.Compass", "CompassShoutMeterHolder.ShoutMeterInstance",
		"CompassShoutMeterHolder.ShoutWarningInstance", "Crosshair", "CrosshairSecondary",
		"StealthMeterInstance", "SubtitleTextHolder", "RolloverNameInstance", "RolloverInfoInstance",
		"GrayBarInstance", "ActivateButton_tf", "WeightTranslated", "ValueTranslated",
		"FloatingQuestMarkerInstance", "FavorBackButtonBase", "Health", "Magica", "Stamina",
		"BottomLeftLockInstance", "BottomRightLockInstance", "ArrowInfoInstance", "MessagesBlock",
		"EnemyHealth_mc", "QuestUpdateBaseInstance", "TopLeftRefInstance", "BottomRightRefInstance"
	};

	void DumpElements(RE::GFxMovieView* a_movie, const RE::GFxValue& a_root)
	{
		logger::info("---- HUD element dump (all values as fractions of the HUD) ----");
		for (const char* name : kKnownElements) {
			RE::GFxValue clip;
			const std::string full = std::string(kHudRoot) + name;
			if (!a_movie->GetVariable(&clip, full.c_str()) || !clip.IsDisplayObject()) {
				logger::info("{}: not found", name);
				continue;
			}
			RE::GFxValue vis;
			clip.GetMember("_visible", &vis);
			Rect   b;
			double ax = 0.0, ay = 0.0;
			const bool hasBounds = GetStageBounds(clip, a_root, b);
			const bool hasAnchor = GetStageAnchor(a_movie, clip, ax, ay);
			logger::info("{}: anchor={} visible={} bounds={}", name,
				hasAnchor ? std::format("({:.3f}, {:.3f})", ax / kStageSize, ay / kStageSize) : "?"s,
				vis.IsBool() ? (vis.GetBool() ? "yes" : "no") : "?",
				hasBounds ? std::format("[{:.3f}, {:.3f}] - [{:.3f}, {:.3f}]", b.left / kStageSize,
								b.top / kStageSize, b.right / kStageSize, b.bottom / kStageSize) :
							"empty"s);
		}
		logger::info("---- Moved mod widgets (vanilla info panel hidden: {}) ----", g_infoPanelHidden.load() ? "yes" : "no");
		for (auto& [path, r] : g_relocations) {
			logger::info("{}: _x/_y {:.1f}, {:.1f} -> {:.1f}, {:.1f} (now {:.1f}, {:.1f}); moved by {:.3f}, {:.3f}; spot [{:.3f}, {:.3f}] - [{:.3f}, {:.3f}]",
				path, r.origX, r.origY, r.appliedX, r.appliedY, Number(r.clip, "_x"), Number(r.clip, "_y"), r.dx, r.dy, r.spot.left,
				r.spot.top, r.spot.right, r.spot.bottom);
		}
		{
			const auto snap = ConfigSnapshot();
			std::scoped_lock lk{ g_piecesMutex };
			logger::info("---- Mod element pieces (last frame) ----");
			for (const auto& p : g_pieces) {
				if (p.index < snap->elements.size() && IsModElement(snap->elements[p.index].path)) {
					logger::info("{}: showing {}, from [{:.3f}, {:.3f}] - [{:.3f}, {:.3f}] to [{:.3f}, {:.3f}] - [{:.3f}, {:.3f}], anchor {}",
						snap->elements[p.index].path, p.showing ? "yes" : "no", p.src.left, p.src.top, p.src.right, p.src.bottom,
						p.dst.left, p.dst.top, p.dst.right, p.dst.bottom, p.hasAnchor ? "yes" : "no");
				}
			}
		}
		logger::info("Palms: left {:.2f}{}, right {:.2f}{} (1 = facing straight up); left-handed mode {}",
			g_palms[0].upness, g_palms[0].up ? " (up)" : "", g_palms[1].upness, g_palms[1].up ? " (up)" : "",
			LeftHandedMode() ? "on" : "off");
		logger::info("---- Other things in the HUD movie (use these paths as they are) ----");
		for (auto& [path, value] : FindOtherHudObjects(a_root)) {
			RE::GFxValue clip = value;
			RE::GFxValue vis;
			clip.GetMember("_visible", &vis);
			Rect       b;
			const bool hasBounds = GetStageBounds(clip, a_root, b);
			logger::info("{}: visible={} alpha={:.0f} bounds={}", path,
				vis.IsBool() ? (vis.GetBool() ? "yes" : "no") : "?", Number(clip, "_alpha"),
				hasBounds ? std::format("[{:.3f}, {:.3f}] - [{:.3f}, {:.3f}]", b.left / kStageSize,
								b.top / kStageSize, b.right / kStageSize, b.bottom / kStageSize) :
							"empty"s);
		}
		logger::info("---- end of dump ----");
	}

	// r minus c, as up to four rectangles appended to a_out.
	void SubtractRect(const Rect& r, const Rect& c, std::vector<Rect>& a_out)
	{
		if (c.right <= r.left || c.left >= r.right || c.bottom <= r.top || c.top >= r.bottom) {
			a_out.push_back(r);
			return;
		}
		if (c.top > r.top) {
			a_out.push_back({ r.left, r.top, r.right, c.top });
		}
		if (c.bottom < r.bottom) {
			a_out.push_back({ r.left, c.bottom, r.right, r.bottom });
		}
		const double t = (std::max)(r.top, c.top);
		const double b = (std::min)(r.bottom, c.bottom);
		if (c.left > r.left) {
			a_out.push_back({ r.left, t, c.left, b });
		}
		if (c.right < r.right) {
			a_out.push_back({ c.right, t, r.right, b });
		}
	}

	double Area(const Rect& r) { return (r.right - r.left) * (r.bottom - r.top); }

	// True if one path is the other or contains it (a parent and its child).
	bool Related(const std::string& a, const std::string& b)
	{
		if (a.empty() || b.empty()) {
			return false;
		}
		auto contains = [](const std::string& outer, const std::string& inner) {
			return inner.size() > outer.size() && inner.compare(0, outer.size(), outer) == 0 &&
			       inner[outer.size()] == '.';
		};
		return a == b || contains(a, b) || contains(b, a);
	}

	// ---- Controller buttons, per hand -----------------------------------------
	//
	// Read from the game's own input events, which say which controller each
	// button press came from. Each hand's held buttons are a bitmask of the
	// game's VR key codes.
	std::array<std::atomic<std::uint64_t>, 2> g_heldButtons{};  // 0 = off hand, 1 = main hand

	struct VRInputSink : RE::BSTEventSink<RE::InputEvent*>
	{
		RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_event, RE::BSTEventSource<RE::InputEvent*>*) override
		{
			for (auto* e = a_event ? *a_event : nullptr; e; e = e->next) {
				auto* button = e->AsButtonEvent();
				if (!button) {
					continue;
				}
				// The VR controllers come in pairs: primary (main hand) then
				// secondary (off hand), for each kind of controller, starting
				// at 3. In left-handed mode the game swaps them, so "main
				// hand" follows the player's setting.
				const int device = static_cast<int>(e->GetDevice());
				if (device < 3 || device > 12) {
					continue;
				}
				const std::size_t hand = (device % 2 == 1) ? 1 : 0;
				const auto        code = button->GetIDCode();
				if (code >= 64) {
					continue;
				}
				const std::uint64_t bit = 1ull << code;
				if (button->IsPressed()) {
					g_heldButtons[hand] |= bit;
				} else {
					g_heldButtons[hand] &= ~bit;
				}
			}
			return RE::BSEventNotifyControl::kContinue;
		}
	};
	VRInputSink g_inputSink;

	// The game's VR key codes for each button choice.
	std::uint64_t ButtonCodes(int a_button)
	{
		switch (a_button) {
		case 0:
			return 1ull << 7;  // A / X
		case 1:
			return 1ull << 1;  // B / Y
		case 5:
			return (1ull << 2) | (1ull << 34);  // grip (both of its codes)
		case 4:
			return 1ull << 33;  // trigger
		case 6:
			return 1ull << 32;  // thumbstick click
		default:
			return 0;
		}
	}

	bool IsVRButtonHeld(int a_button, int a_hand)
	{
		const std::uint64_t codes = ButtonCodes(a_button);
		const bool          offHand = (g_heldButtons[0].load() & codes) != 0;
		const bool          mainHand = (g_heldButtons[1].load() & codes) != 0;
		return a_hand == 1 ? offHand : a_hand == 2 ? mainHand : (offHand || mainHand);
	}

	// Draining meters shown smoothly. Both the shout cooldown and the breath
	// timer count down steadily, then hold still for about a second at a few
	// percent before dropping to zero. This keeps the shown value going down
	// at the rate it was already falling while the real one holds still, so
	// the bar shrinks smoothly to zero. A rise (a new shout, surfacing) is
	// shown at once.
	struct SmoothDrain
	{
		float shown = 0.0f;
		float last = 0.0f;
		float rate = 0.0f;  // fraction per second it was falling at

		float Update(float a_target, float a_dt)
		{
			if (a_dt <= 0.0f) {
				return shown;
			}
			if (a_target > shown + 0.02f || a_target > last + 0.02f) {
				shown = a_target;  // refilled or restarted
				rate = 0.0f;
			} else if (a_target < last - 1e-5f) {
				const float measured = (last - a_target) / a_dt;
				rate = rate > 0.0f ? rate * 0.8f + measured * 0.2f : measured;
				shown = (std::min)(shown, a_target);
			} else if (a_target > 0.0f && rate > 0.0f) {
				shown = (std::max)(0.0f, shown - rate * a_dt);  // holding still: keep going down
			}
			if (a_target <= 0.0f) {
				shown = 0.0f;
			}
			last = a_target;
			return shown;
		}
	};

	// The stat bars that can fade out when full, and the HUD script's meter
	// object for each, whose CurrentPercent is exactly what the bar shows.
	const char* StatMeterFor(const std::string& a_path)
	{
		if (a_path == "Health") {
			return "HealthMeterLeft";
		}
		if (a_path == "Magica") {
			return "MagickaMeter";
		}
		if (a_path == "Stamina") {
			return "StaminaMeter";
		}
		return nullptr;
	}

	// Works out this frame's pieces from the live HUD. Called right after the
	// HUD's scripts run, so it sees exactly what is about to be drawn.
	void UpdatePieces(RE::GFxMovieView* a_movie, bool a_dump)
	{
		if (!a_movie) {
			return;
		}
		RE::GFxValue root;
		if (!a_movie->GetVariable(&root, "_root")) {
			return;
		}

		// The objects other mods have put in the HUD movie, found twice a
		// second along with the mod elements below. Only the list is kept:
		// where each one is, and whether it's showing, is read every frame.
		// Periodic work is spread over different frames so it never piles up
		// in one: the widget scan runs on frames 0, 30, 60...; the vanilla
		// mesh renaming on 15, 135...; the caches refresh one entry a frame.
		static std::uint64_t frameNumber = 0;
		++frameNumber;

		static std::vector<std::pair<std::string, RE::GFxValue>> otherObjects;
		static std::unordered_set<std::string>                   drawingObjects;  // the ones that draw something
		static RE::GFxMovieView*                                 otherObjectsMovie = nullptr;
		bool                                                     scanNow = false;
		if (a_movie != otherObjectsMovie) {
			otherObjects.clear();  // a different movie: find its objects straight away
			drawingObjects.clear();
			g_relocations.clear();  // their clips belonged to the old movie
			g_selfPositioned.clear();
			otherObjectsMovie = a_movie;
			scanNow = true;
		}

		// Keep moved widgets where we put them, every frame. If a widget's mod
		// has moved it meanwhile (from its MCM, say), that's its new position.
		const bool relocating = g_infoPanelHidden.load();
		if (!relocating) {
			RestoreRelocations();
		} else {
			const auto now = std::chrono::steady_clock::now();
			for (auto it = g_relocations.begin(); it != g_relocations.end();) {
				auto&        r = it->second;
				const double x = Number(r.clip, "_x");
				const double y = Number(r.clip, "_y");
				if (std::abs(x - r.appliedX) > 0.01 || std::abs(y - r.appliedY) > 0.01) {
					// Something moved it. Its mod moving it once (from its MCM,
					// say) is fine: that's its new home, and the move is kept.
					// But a widget that keeps moving itself is positioning
					// itself, and moving it would fight that (and could push
					// it right off the HUD): put it back and leave it alone.
					const double ourX = r.appliedX - r.origX;
					const double ourY = r.appliedY - r.origY;
					if (r.externalMoves == 0 || now - r.firstExternalMove > std::chrono::seconds(3)) {
						r.externalMoves = 0;
						r.firstExternalMove = now;
					}
					if (++r.externalMoves >= 3) {
						r.clip.SetMember("_x", RE::GFxValue(x - ourX));
						r.clip.SetMember("_y", RE::GFxValue(y - ourY));
						logger::info("Mod widget {} positions itself; leaving it where its mod puts it", it->first);
						g_selfPositioned.insert(it->first);
						it = g_relocations.erase(it);
						continue;
					}
					r.origX = x;
					r.origY = y;
					r.appliedX = x + ourX;
					r.appliedY = y + ourY;
				}
				r.clip.SetMember("_x", RE::GFxValue(r.appliedX));
				r.clip.SetMember("_y", RE::GFxValue(r.appliedY));
				++it;
			}
		}

		// Mod-added elements: checked twice a second, since mods add their
		// widgets a little after the game loads. Widget elements are pointed
		// at wherever their widget is now (or nowhere, if it isn't there).
		// New ones join the list, shown where their mod puts them and marked
		// as detected, so they aren't saved unless changed.
		{
			if (frameNumber % 30 == 1 || g_layoutChanged.load() || scanNow) {
				// One walk gives both the mod elements and the object list for the
				// cut-outs (whose boxes are still read every frame).
				const auto mods = FindModElements(root, &otherObjects);

				// Which of those actually draw something (a disabled widget
				// often stays in the HUD, drawing nothing).
				drawingObjects.clear();
				for (auto& [path, value] : otherObjects) {
					RE::GFxValue c = value;
					if (DrawsSomething(c, root)) {
						drawingObjects.insert(path);
					}
				}

				// Move mod widgets that sit on vanilla elements to free space.
				if (relocating) {
					// Every vanilla element's box (shown or not: a hidden one,
					// like the arrow count, can appear at any moment).
					std::vector<Rect> vanilla;
					for (const auto name : kKnownElements) {
						if (name == "TopLeftRefInstance" || name == "BottomRightRefInstance") {
							continue;  // invisible layout markers
						}
						RE::GFxValue c;
						Rect         b;
						const std::string full = FullHudPath(std::string(name));
						if (a_movie->GetVariable(&c, full.c_str()) && c.IsDisplayObject() && GetStageBounds(c, root, b) &&
							b.right > b.left && b.bottom > b.top) {
							vanilla.push_back({ b.left / kStageSize, b.top / kStageSize, b.right / kStageSize, b.bottom / kStageSize });
						}
					}
					auto overlapsAny = [](const Rect& a_r, const std::vector<Rect>& a_list, double a_pad) {
						for (const auto& o : a_list) {
							if (a_r.left < o.right + a_pad && a_r.right > o.left - a_pad && a_r.top < o.bottom + a_pad &&
								a_r.bottom > o.top - a_pad) {
								return true;
							}
						}
						return false;
					};

					std::vector<Rect> taken;  // spots given to widgets this scan
					std::unordered_set<std::string> keep;

					// Where every other drawing mod widget sits right now (its
					// own spot if we've moved it), so a moved widget never lands
					// on another mod's widget either.
					std::unordered_map<std::string, Rect> modBoxes;
					for (const auto& m : mods) {
						if (!drawingObjects.contains(m.moviePath)) {
							continue;
						}
						RE::GFxValue c;
						Rect         b;
						if (a_movie->GetVariable(&c, m.moviePath.c_str()) && c.IsDisplayObject() && GetStageBounds(c, root, b)) {
							modBoxes[m.moviePath] = { b.left / kStageSize, b.top / kStageSize, b.right / kStageSize, b.bottom / kStageSize };
						}
					}
					auto overlapsOtherWidget = [&](const Rect& a_r, const std::string& a_self) {
						for (const auto& [path, box] : modBoxes) {
							if (path != a_self && a_r.left < box.right + 0.005 && a_r.right > box.left - 0.005 &&
								a_r.top < box.bottom + 0.005 && a_r.bottom > box.top - 0.005) {
								return true;
							}
						}
						return false;
					};
					for (const auto& m : mods) {
						if (g_selfPositioned.contains(m.moviePath)) {
							continue;  // it positions itself: leave it alone
						}
						// A widget we've already moved stays moved while it isn't
						// drawing (many only appear now and then), so it never
						// lands back on a vanilla element when it next appears.
						if (!drawingObjects.contains(m.moviePath)) {
							if (auto it = g_relocations.find(m.moviePath); it != g_relocations.end()) {
								keep.insert(m.moviePath);
								taken.push_back(it->second.spot);  // its spot stays reserved
							}
							continue;
						}
						RE::GFxValue c;
						Rect         b;
						if (!a_movie->GetVariable(&c, m.moviePath.c_str()) || !c.IsDisplayObject() || !GetStageBounds(c, root, b)) {
							if (auto it = g_relocations.find(m.moviePath); it != g_relocations.end()) {
								keep.insert(m.moviePath);  // no box right now: keep it as it is
								taken.push_back(it->second.spot);
							}
							continue;
						}
						Rect now{ b.left / kStageSize, b.top / kStageSize, b.right / kStageSize, b.bottom / kStageSize };
						// Where its mod has it: undo our move, if any.
						double dx = 0.0, dy = 0.0;
						const bool moved = RelocationOf(m.moviePath, dx, dy);
						// A moved widget that isn't where we put it is laying
						// itself out: put it back and leave it alone.
						if (moved) {
							const auto& spot = g_relocations[m.moviePath].spot;
							const bool offHud = now.left < 0.0 || now.top < 0.0 || now.right > 1.0 || now.bottom > 1.0;
							if (offHud || std::abs(now.left - spot.left) > 0.02 || std::abs(now.top - spot.top) > 0.02) {
								auto& r = g_relocations[m.moviePath];
								r.clip.SetMember("_x", RE::GFxValue(r.origX));
								r.clip.SetMember("_y", RE::GFxValue(r.origY));
								g_relocations.erase(m.moviePath);
								g_selfPositioned.insert(m.moviePath);
								logger::info("Mod widget {} didn't stay where it was moved; leaving it where its mod puts it", m.moviePath);
								continue;
							}
						}
						Rect home{ now.left - dx, now.top - dy, now.right - dx, now.bottom - dy };
						if (!overlapsAny(home, vanilla, 0.0)) {
							continue;  // not in the way: leave it (and move it back if we'd moved it)
						}
						// Already moved, and its spot is still free: keep it.
						if (moved && !overlapsAny(now, vanilla, 0.005) && !overlapsAny(now, taken, 0.005) &&
							now.left >= 0.0 && now.top >= 0.0 && now.right <= 1.0 && now.bottom <= 1.0) {
							g_relocations[m.moviePath].spot = now;
							taken.push_back(now);
							keep.insert(m.moviePath);
							continue;
						}
						// Find the nearest free spot of the same size on the stage.
						const double w = home.right - home.left;
						const double h = home.bottom - home.top;
						bool         found = false;
						Rect         best{};
						double       bestDist = 1e9;
						for (double y = 0.005; y + h <= 0.995; y += 0.01) {
							for (double x = 0.005; x + w <= 0.995; x += 0.01) {
								const Rect r{ x, y, x + w, y + h };
								if (overlapsAny(r, vanilla, 0.005) || overlapsAny(r, taken, 0.005) || overlapsOtherWidget(r, m.moviePath)) {
									continue;
								}
								const double d = std::hypot(x - home.left, y - home.top);
								if (d < bestDist) {
									bestDist = d;
									best = r;
									found = true;
								}
							}
						}
						if (!found) {
							continue;  // nowhere free: leave it where it is
						}
						double sx = 0.0, sy = 0.0;
						if (!ParentStageScale(a_movie, c, sx, sy)) {
							continue;
						}
						Relocation r;
						r.clip = c;
						if (moved) {
							r.origX = g_relocations[m.moviePath].origX;
							r.origY = g_relocations[m.moviePath].origY;
						} else {
							r.origX = Number(c, "_x");
							r.origY = Number(c, "_y");
						}
						r.dx = best.left - home.left;
						r.dy = best.top - home.top;
						r.spot = best;
						r.appliedX = r.origX + r.dx * kStageSize / sx;
						r.appliedY = r.origY + r.dy * kStageSize / sy;
						c.SetMember("_x", RE::GFxValue(r.appliedX));
						c.SetMember("_y", RE::GFxValue(r.appliedY));

						// Check it really landed in its spot, fully on the HUD
						// (so it's drawn and our copy can show it). If not (it
						// lays itself out, or its parts don't move with it),
						// put it straight back and leave it alone.
						{
							Rect after;
							const bool landed =
								GetStageBounds(c, root, after) && std::abs(after.left / kStageSize - best.left) < 0.01 &&
								std::abs(after.top / kStageSize - best.top) < 0.01 && after.left >= 0.0 && after.top >= 0.0 &&
								after.right <= kStageSize && after.bottom <= kStageSize;
							if (!landed) {
								c.SetMember("_x", RE::GFxValue(r.origX));
								c.SetMember("_y", RE::GFxValue(r.origY));
								g_relocations.erase(m.moviePath);
								g_selfPositioned.insert(m.moviePath);
								logger::info("Mod widget {} couldn't be moved cleanly; leaving it where its mod puts it", m.moviePath);
								continue;
							}
						}
						if (!moved) {
							logger::info("Moved mod widget {} out of the vanilla HUD's way (our HUD still shows it where its mod put it)",
								m.moviePath);
						}
						g_relocations[m.moviePath] = r;
						taken.push_back(best);
						keep.insert(m.moviePath);
					}
					// Widgets whose home is no longer in the way (their mod moved
					// them somewhere clear), or that are gone: back home.
					for (auto it = g_relocations.begin(); it != g_relocations.end();) {
						if (!keep.contains(it->first)) {
							it->second.clip.SetMember("_x", RE::GFxValue(it->second.origX));
							it->second.clip.SetMember("_y", RE::GFxValue(it->second.origY));
							it = g_relocations.erase(it);
						} else {
							++it;
						}
					}
				}

				const auto&      modsRef = mods;
				std::scoped_lock lk{ g_configMutex };
				bool             changed = false;
				for (auto& el : g_config.elements) {
					if (IsWidgetElement(el.path)) {
						std::string found;
						for (const auto& m : modsRef) {
							if (m.id == el.path) {
								found = m.moviePath;
							}
						}
						if (found != el.moviePath) {
							el.moviePath = std::move(found);
							changed = true;
						}
					}
				}
				for (const auto& m : mods) {
					const bool known = std::any_of(g_config.elements.begin(), g_config.elements.end(),
						[&](const ElementConfig& e) { return e.path == m.id; });
					if (!known) {
						g_config.elements.push_back(FreshWidgetElement(m.id, m.moviePath));
						changed = true;
						logger::info("Found a mod-added HUD element: {} at {}", m.id, m.moviePath);
					}
				}
				// Custom meters set by scripts or plugins get an element too.
				{
					std::vector<std::string> ids;
					{
						std::scoped_lock mlk{ g_meterMutex };
						for (const auto& [id, value] : g_meterValues) {
							ids.push_back(id);
						}
					}
					for (const auto& id : ids) {
						const std::string path = std::string(kCustomMeterPrefix) + id;
						const bool        known = std::any_of(g_config.elements.begin(), g_config.elements.end(),
							   [&](const ElementConfig& e) { return e.path == path; });
						if (!known) {
							g_config.elements.push_back(FreshMeterElement(path));
							changed = true;
						}
					}
				}
				if (changed) {
					PublishConfigLocked();
				}
			}
		}

		// This frame's config: a shared read-only snapshot, not a copy.
		const auto    snapshot = ConfigSnapshot();
		const Config& cfg = *snapshot;

		RE::GFxValue framePoint;  // reused for every anchor lookup this frame

		static std::unordered_map<std::string, bool> warnedMissing;
		// Element lookups are cached: finding a clip by its path string every
		// frame is one of the costlier Scaleform calls. The cache is cleared
		// every couple of seconds and whenever the HUD movie changes, so
		// clips that appear later (mod widgets) or get recreated are found.
		static std::unordered_map<std::string, RE::GFxValue> clipCache;
		static RE::GFxMovieView*                              cachedMovie = nullptr;
		static std::size_t                                    evictCursor = 0;
		if (a_movie != cachedMovie || a_dump) {
			clipCache.clear();
			cachedMovie = a_movie;
		} else if (!clipCache.empty()) {
			// Refresh one entry per frame, in turn, rather than all at once:
			// every entry is looked up afresh within about a second.
			clipCache.erase(std::next(clipCache.begin(), static_cast<std::ptrdiff_t>(evictCursor++ % clipCache.size())));
		}
		auto findClip = [&](const std::string& a_path, RE::GFxValue& a_out) {
			if (auto it = clipCache.find(a_path); it != clipCache.end()) {
				a_out = it->second;
				return true;
			}
			const std::string full = FullHudPath(a_path);
			if (a_movie->GetVariable(&a_out, full.c_str()) && a_out.IsDisplayObject()) {
				clipCache.emplace(a_path, a_out);
				return true;
			}
			return false;
		};

		// The last place each element was seen, so edit mode can still show
		// an outline for elements with nothing to show right now (an empty
		// message area, say). Cleared when the config changes.
		static std::unordered_map<std::size_t, Piece> lastSeen;
		static std::size_t                            lastConfigSize = 0;
		if (cfg.elements.size() != lastConfigSize || g_layoutChanged.exchange(false)) {
			lastSeen.clear();
			lastConfigSize = cfg.elements.size();
		}

		// Everything the game is drawing right now, with its box. Used to cut
		// smaller elements out of bigger elements' pieces where they overlap.
		struct Occupied
		{
			std::string path;
			Rect        box;
			bool        foreign = false;  // from another mod, outside the vanilla HUD
		};
		// Kept between frames (cleared, not rebuilt), so their memory is reused.
		static std::vector<Occupied> occupied;
		occupied.clear();

		// Each element's box is read from the movie at most once per frame:
		// the cut-outs and the placement below both need it.
		static std::unordered_map<std::string, std::optional<Rect>> boxes;
		boxes.clear();
		auto boxOf = [&](const std::string& a_path, RE::GFxValue& a_clip, Rect& a_out) {
			auto it = boxes.find(a_path);
			if (it == boxes.end()) {
				Rect b;
				it = boxes.emplace(a_path, GetStageBounds(a_clip, root, b) ? std::optional<Rect>(b) : std::nullopt).first;
			}
			if (!it->second) {
				return false;
			}
			a_out = *it->second;
			return true;
		};

		// The vanilla elements to check for cut-outs: only rebuilt when the
		// config changes.
		static std::vector<std::string>      allPaths;
		static std::shared_ptr<const Config> allPathsFor;
		if (allPathsFor != snapshot) {
			allPathsFor = snapshot;
			allPaths.assign(kKnownElements.begin(), kKnownElements.end());
			for (const auto& el : cfg.elements) {
				for (const auto* p : { &el.path, &el.measure }) {
					if (!p->empty() && !IsDrawnElement(*p) && !IsWidgetElement(*p) &&
						std::find(allPaths.begin(), allPaths.end(), *p) == allPaths.end()) {
						allPaths.push_back(*p);
					}
				}
			}
		}
		for (const auto& path : allPaths) {
			// The HUD's two layout markers are invisible reference points the
			// HUD's script uses for positioning; they draw nothing, so they
			// mustn't cut anything (the top-left one sits right where a second
			// notification appears).
			if (path == "TopLeftRefInstance" || path == "BottomRightRefInstance") {
				continue;
			}
			RE::GFxValue c;
			if (!findClip(path, c)) {
				continue;
			}
			RE::GFxValue vis;
			if (c.GetMember("_visible", &vis) && vis.IsBool() && !vis.GetBool()) {
				continue;
			}
			if (Number(c, "_alpha") <= 0.0) {
				continue;
			}
			Rect b;
			if (boxOf(path, c, b)) {
				occupied.push_back({ path, { b.left / kStageSize, b.top / kStageSize, b.right / kStageSize,
											   b.bottom / kStageSize } });
			}
		}

		UpdatePalms();
		auto*      player = RE::PlayerCharacter::GetSingleton();
		const bool inCombat = player && player->IsInCombat();
		const bool weaponDrawn = player && player->AsActorState() && player->AsActorState()->IsWeaponDrawn();
		const bool editMode = g_editMode;

		// Whether an element's show mode wants it shown right now. Edit mode
		// previews everything that isn't set to hidden, whatever the state,
		// so all of it can be arranged.
		// Shown while any of its ticked situations applies.
		auto wantedNow = [&](const ElementConfig& a_el) {
			const auto& s = a_el.show;
			if (s.hidden) {
				return false;
			}
			if (s.Always() || editMode) {
				return true;
			}
			if ((s.when & kShowInCombat && inCombat) || (s.when & kShowOutOfCombat && !inCombat) ||
				(s.when & kShowWeaponDrawn && weaponDrawn) || (s.when & kShowWeaponSheathed && !weaponDrawn) ||
				(s.when & kShowButtonHeld && IsVRButtonHeld(a_el.button, a_el.hand)) ||
				(s.when & kShowPalmUp && IsPalmUp(a_el.palmHand))) {
				return true;
			}
			for (const auto& [id, invert] : s.conditions) {
				if (StateSideOn(id, invert)) {
					return true;
				}
			}
			return false;
		};


		// Things other mods draw into the HUD movie. Whatever their size, they
		// are cut out of our pieces, since they aren't part of the vanilla
		// elements we copy (an active effects display sitting right next to
		// the sneak eye, say). Only ones that are visible and not huge, so
		// an empty full-screen container can't punch a hole in everything.
		// Ones listed as elements themselves aren't cut from their own piece.
		for (auto& [path, value] : otherObjects) {
			if (!drawingObjects.contains(path)) {
				continue;  // draws nothing (a disabled widget, say): nothing to cut out
			}
			RE::GFxValue c = value;
			RE::GFxValue vis;
			if (c.GetMember("_visible", &vis) && vis.IsBool() && !vis.GetBool()) {
				continue;
			}
			if (Number(c, "_alpha") <= 0.0) {
				continue;
			}
			Rect b;
			if (GetStageBounds(c, root, b)) {
				Rect box{ b.left / kStageSize, b.top / kStageSize, b.right / kStageSize, b.bottom / kStageSize };
				if (Area(box) < 0.25) {
					occupied.push_back({ path, box, true });
				}
			}
		}

		// Swapped with the published list at the end, so the previous frame's
		// memory is reused rather than reallocated.
		static std::vector<Piece> pieces;
		pieces.clear();
		for (std::size_t i = 0; i < cfg.elements.size(); ++i) {
			const auto& el = cfg.elements[i];

			// Elements the plugin draws: just a box on the plane.
			if (IsDrawnElement(el.path)) {
				Piece p;
				p.index = i;
				p.drawn = true;
				p.plane = (std::min)(el.plane, kPlaneCount - 1);
				p.opacity = static_cast<float>(el.opacity);
				const double cx = el.x.value_or(0.5);
				const double cy = el.y.value_or(0.5);
				p.dst = { cx - el.width * 0.5, cy - el.height * 0.5, cx + el.width * 0.5, cy + el.height * 0.5 };
				p.src = p.dst;
				p.rotation = el.path == kCrosshairPath ? 0 : el.rotation;
				p.showing = wantedNow(el);
				pieces.push_back(p);
				continue;
			}

			// Hidden elements don't need reading at all, except in edit mode,
			// where their outlines are shown.
			if (el.show.hidden && !editMode) {
				continue;
			}

			// Mod widgets that aren't present (the mod isn't installed, or
			// hasn't added it yet) are skipped quietly.
			const std::string moviePath = ElementMoviePath(el);
			if (moviePath.empty()) {
				continue;
			}
			RE::GFxValue clip;
			if (!findClip(moviePath, clip)) {
				if (!warnedMissing[el.path]) {
					warnedMissing[el.path] = true;
					logger::warn("Element not found: {}", el.path);
				}
				continue;
			}

			RE::GFxValue boxClip = clip;
			std::string  boxPath = moviePath;
			if (!el.measure.empty()) {
				RE::GFxValue other;
				if (findClip(el.measure, other)) {
					boxClip = other;
					boxPath = el.measure;
				}
			}

			Piece p;
			p.index = i;
			p.plane = (std::min)(el.plane, kPlaneCount - 1);
			p.opacity = static_cast<float>(el.opacity);
			p.flipX = el.flipX;
			p.flipY = el.flipY;
			p.rotation = el.rotation;

			double liveAx = 0.0, liveAy = 0.0;  // where the anchor really is this frame
			{
				double ax, ay;
				if (GetStageAnchor(a_movie, clip, ax, ay, &framePoint)) {
					p.hasAnchor = true;
					p.ax = ax / kStageSize;
					p.ay = ay / kStageSize;
					liveAx = p.ax;
					liveAy = p.ay;
				}
			}

			// A mod widget we've moved out of the vanilla HUD's way is still
			// placed where its mod put it.
			if (p.hasAnchor) {
				double rdx = 0.0, rdy = 0.0;
				if (RelocationOf(moviePath, rdx, rdy)) {
					p.ax -= rdx;
					p.ay -= rdy;
				}
			}

			// The health, magicka and stamina bars and the two enchantment
			// charge meters are placed from fixed
			// anchor points: where vanilla's HUD keeps them normally. Two
			// things would otherwise move them on our HUD: the HUD's own
			// script jumps them up to an "alert" position when they run low,
			// and HUD mods (VR HUD UI Reworked, say) put them in slightly
			// different places. With fixed anchors, the bars sit where you put
			// them however low they get and whichever HUD is installed, while
			// still playing their warning animations. Nothing in the game is
			// changed: only where we draw our copy, so it only applies while
			// our HUD is drawing.
			if (p.hasAnchor) {
				struct FixedAnchor
				{
					std::string_view path;
					double           x, y;  // vanilla's normal anchor, fractions of the HUD
				};
				constexpr std::array kFixedAnchors{
					FixedAnchor{ "Health", 0.531, 0.523 },
					FixedAnchor{ "Magica", 0.053, 0.527 },
					FixedAnchor{ "Stamina", 1.005, 0.527 },
					FixedAnchor{ "BottomLeftLockInstance", 0.052, 0.569 },   // left-hand enchantment charge
					FixedAnchor{ "BottomRightLockInstance", 1.011, 0.575 },  // right-hand enchantment charge
				};
				for (const auto& fixed : kFixedAnchors) {
					if (el.path == fixed.path) {
						p.ax = fixed.x;
						p.ay = fixed.y;
					}
				}
			}

			Rect b;
			bool placed = false;
			if (boxOf(boxPath, boxClip, b)) {
				p.src = { std::clamp(b.left / kStageSize - kPad + el.crop[0], 0.0, 1.0),
					std::clamp(b.top / kStageSize - kPad + el.crop[1], 0.0, 1.0),
					std::clamp(b.right / kStageSize + kPad - el.crop[2], 0.0, 1.0),
					std::clamp(b.bottom / kStageSize + kPad - el.crop[3], 0.0, 1.0) };

				if (p.src.right > p.src.left && p.src.bottom > p.src.top) {
					const double sx = el.width;
					const double sy = el.height;
					if (el.x && el.y) {
						// Center the box on the target.
						const double hw = (p.src.right - p.src.left) * 0.5 * sx;
						const double hh = (p.src.bottom - p.src.top) * 0.5 * sy;
						p.dst = { *el.x - hw, *el.y - hh, *el.x + hw, *el.y + hh };
						placed = true;
					} else {
						// Keep the element's anchor where vanilla has it (plus
						// any offset) and scale around that anchor.
						if (p.hasAnchor) {
							// Position from the (possibly pinned) anchor; the
							// element's shape around its real, live anchor.
							const double ox = p.ax + el.dx.value_or(0.0);
							const double oy = p.ay + el.dy.value_or(0.0);
							p.dst = { ox + (p.src.left - liveAx) * sx, oy + (p.src.top - liveAy) * sy,
								ox + (p.src.right - liveAx) * sx, oy + (p.src.bottom - liveAy) * sy };
							placed = true;
						}
					}
				}
			}

			if (placed) {
				// Cut out any smaller element overlapping this one's box. Its
				// own parts and children (and its measure element) are not
				// cut, and a bigger element never cuts into a smaller one, so
				// large invisible containers can't punch holes in things.
				p.parts = { p.src };
				const double myArea = Area(p.src);
				for (const auto& o : occupied) {
					if (Related(o.path, moviePath) || Related(o.path, el.measure) || (!o.foreign && Area(o.box) >= myArea)) {
						continue;
					}
					std::vector<Rect> next;
					for (const auto& part : p.parts) {
						SubtractRect(part, o.box, next);
					}
					p.parts = std::move(next);
				}

				// Drawn only if the config wants it and the game is showing
				// it right now (a full health bar is hidden, for example).
				RE::GFxValue vis;
				const bool gameHides = clip.GetMember("_visible", &vis) && vis.IsBool() && !vis.GetBool();
				p.showing = wantedNow(el) && !gameHides;

				// Fading out when full (health, magicka, stamina): once the bar
				// has been full for a moment, it fades away, and it's back at
				// once when the stat drops. Not in edit mode.
				if (el.fadeWhenFull && !editMode) {
					if (const char* meter = StatMeterFor(el.path)) {
						using clock = std::chrono::steady_clock;
						static std::unordered_map<std::string, clock::time_point> fullSince;
						RE::GFxValue      percent;
						const std::string var = std::string(kHudRoot) + meter + ".CurrentPercent";
						const bool        full = a_movie->GetVariable(&percent, var.c_str()) && percent.IsNumber() &&
						                  percent.GetNumber() >= 99.5;
						const auto now = clock::now();
						if (!full) {
							fullSince.erase(el.path);
						} else {
							const auto  since = fullSince.try_emplace(el.path, now).first->second;
							const float t = std::chrono::duration<float>(now - since).count();
							constexpr float kHold = 1.0f, kFade = 1.0f;  // seconds
							const float     factor = t <= kHold ? 1.0f : std::clamp(1.0f - (t - kHold) / kFade, 0.0f, 1.0f);
							p.opacity *= factor;
							if (factor <= 0.0f) {
								p.showing = false;
							}
						}
					}
				}
				lastSeen[i] = p;
				pieces.push_back(p);
			} else if (auto it = lastSeen.find(i); it != lastSeen.end()) {
				Piece old = it->second;
				old.showing = false;
				pieces.push_back(old);
			}
		}

		// ---- Our shout meter
		ShoutMeterState sm;
		{
			using clock = std::chrono::steady_clock;
			static float             peak = 0.0f;       // full cooldown of the last shout
			static float             lastRemaining = 0.0f;
			static clock::time_point shoutedAt;
			static double            idleWarningFrame = -1.0;
			static clock::time_point flashUntil;

			const auto now = clock::now();
			float      remaining = 0.0f;
			if (player) {
				if (auto* process = player->GetActorRuntimeData().currentProcess) {
					remaining = process->GetVoiceRecoveryTime();
				}
			}
			if (remaining > lastRemaining + 0.05f) {
				peak = remaining;  // a new shout: its full cooldown
				shoutedAt = now;
			}
			lastRemaining = remaining;

			// Vanilla plays an animation on ShoutWarningInstance when you
			// try to shout too early; when its frame moves off the idle
			// frame, flash ours too.
			RE::GFxValue warning;
			if (findClip("CompassShoutMeterHolder.ShoutWarningInstance", warning)) {
				const double frame = Number(warning, "_currentframe");
				if (idleWarningFrame < 0.0) {
					idleWarningFrame = frame;
				}
				if (frame != idleWarningFrame) {
					static int logged = 0;
					if (now >= flashUntil && logged < 5) {
						++logged;
						logger::info("Shout warning: frame {} (idle {}), flashing the shout meter", frame, idleWarningFrame);
					}
					flashUntil = now + std::chrono::milliseconds(600);
				}
			}

			float fadeInSeconds = 1.0f;
			for (const auto& el : cfg.elements) {
				if (el.path == kShoutMeterPath) {
					fadeInSeconds = el.fadeInSeconds;
				}
			}

			static SmoothDrain               drain;
			static clock::time_point         lastUpdate = now;
			const float                      dt = std::chrono::duration<float>(now - lastUpdate).count();
			lastUpdate = now;

			const bool  cooling = peak > 0.0f && remaining > 0.0f;
			const float shown = drain.Update(cooling ? std::clamp(remaining / peak, 0.0f, 1.0f) : 0.0f, dt);
			sm.fraction = shown;
			const float sinceShout = std::chrono::duration<float>(now - shoutedAt).count();
			const float fadeIn = fadeInSeconds > 0.0f ? std::clamp(sinceShout / fadeInSeconds, 0.0f, 1.0f) : 1.0f;
			const float fadeOut = std::clamp(shown * peak / 0.3f, 0.0f, 1.0f);  // fades over the last 0.3 s shown
			sm.alpha = cooling ? (std::min)(fadeIn, fadeOut) : 0.0f;
			sm.flashing = now < flashUntil;
			if (sm.flashing) {
				sm.alpha = 1.0f;  // a too-early attempt always shows
			}
			if (editMode && !cooling && !sm.flashing) {
				// Preview in edit mode, so it can be seen while arranging.
				sm.fraction = 0.6f;
				sm.alpha = 1.0f;
			}
		}

		// ---- Our breath meter. The game counts each actor's breath down in
		// its process data while underwater; full breath is the game's own
		// formula from two settings (as Oxygen Meter by powerofthree does).
		// Shown while the player is submerged past 87% of their height and
		// can't breathe water; flashes from 20% left, and on while drowning.
		ShoutMeterState bm;
		{
			using clock = std::chrono::steady_clock;
			static float             shownAlpha = 0.0f;
			static clock::time_point lastUpdate = clock::now();
			const auto               now = clock::now();
			const float              dt = std::chrono::duration<float>(now - lastUpdate).count();
			lastUpdate = now;

			bool  underwater = false;
			float fraction = 1.0f;
			float total = 20.0f;
			if (player) {
				auto* avOwner = player->AsActorValueOwner();
				const bool waterBreathing =
					avOwner && avOwner->GetActorValue(RE::ActorValue::kWaterBreathing) > 0.0001f;
				underwater = !waterBreathing &&
				             player->IsPointSubmergedMoreThan(player->GetPosition(), player->GetParentCell(), 0.875f);
				if (underwater) {
					// Looked up once (by name, which is slow), then kept.
					static RE::Setting* base = nullptr;
					static RE::Setting* mult = nullptr;
					if (!base || !mult) {
						if (auto* settings = RE::GameSettingCollection::GetSingleton()) {
							base = settings->GetSetting("fActorSwimBreathBase");
							mult = settings->GetSetting("fActorSwimBreathMult");
						}
					}
					total = (base ? base->GetFloat() : 20.0f) + 50.0f * (mult ? mult->GetFloat() : 0.0f);
					auto* process = player->GetActorRuntimeData().currentProcess;
					auto* high = process ? process->high : nullptr;
					if (total > 1.0f && high) {
						fraction = std::clamp(high->breathTimer / total, 0.0f, 1.0f);
					}
				}
			}

			float fadeInSeconds = 0.3f;
			for (const auto& el : cfg.elements) {
				if (el.path == kBreathMeterPath) {
					fadeInSeconds = el.fadeInSeconds;
				}
			}
			// Fade in when going under, out (over half a second) on surfacing.
			if (underwater) {
				shownAlpha = fadeInSeconds > 0.0f ? (std::min)(1.0f, shownAlpha + dt / fadeInSeconds) : 1.0f;
			} else {
				shownAlpha = (std::max)(0.0f, shownAlpha - dt / 0.5f);
			}
			static SmoothDrain drain;
			const float        shown = drain.Update(underwater ? fraction : 1.0f, dt);
			bm.alpha = shownAlpha;
			bm.fraction = shown;
			bm.flashing = underwater && shown <= 0.2f;
			bm.empty = underwater && shown <= 0.0f;
			if (editMode && !underwater) {
				bm.fraction = 0.6f;  // preview while arranging
				bm.alpha = 1.0f;
			}
		}

		// ---- Custom meters: values from scripts and plugins, or from the game
		// value their config names.
		std::unordered_map<std::string, ShoutMeterState> customMeters;
		{
			static std::unordered_map<std::string, RE::TESForm*> formCache;  // looked up once per spec
			auto lookupForm = [&](const std::string& a_spec) -> RE::TESForm* {
				if (auto it = formCache.find(a_spec); it != formCache.end()) {
					return it->second;
				}
				RE::TESForm* form = nullptr;
				const auto   bar = a_spec.find('|');
				auto*        data = RE::TESDataHandler::GetSingleton();
				if (bar != std::string::npos && data) {
					try {
						const auto id = static_cast<RE::FormID>(std::stoul(a_spec.substr(bar + 1), nullptr, 16));
						form = data->LookupForm(id, a_spec.substr(0, bar));
					} catch (const std::exception&) {
					}
				}
				if (!form) {
					logger::warn("Custom meter: couldn't find {}", a_spec);
				}
				formCache.emplace(a_spec, form);
				return form;
			};
			for (const auto& el : cfg.elements) {
				if (!IsCustomMeter(el.path)) {
					continue;
				}
				ShoutMeterState st;
				st.alpha = 1.0f;
				if (!el.sourceType.empty()) {
					double v = 0.0;
					bool   ok = false;
					if (el.sourceType == "global") {
						if (auto* g = lookupForm(el.sourceForm); g && g->Is(RE::FormType::Global)) {
							v = static_cast<RE::TESGlobal*>(g)->value;
							ok = true;
						}
					} else if (el.sourceType == "questStage") {
						if (auto* q = lookupForm(el.sourceForm); q && q->Is(RE::FormType::Quest)) {
							v = static_cast<RE::TESQuest*>(q)->GetCurrentStageID();
							ok = true;
						}
					} else if (el.sourceType == "actorValue" && player) {
						const auto av = RE::ActorValueList::LookupActorValueByName(el.sourceForm.c_str());
						if (av != RE::ActorValue::kNone) {
							v = player->AsActorValueOwner()->GetActorValue(av);
							ok = true;
						}
					}
					const double range = el.sourceMax - el.sourceMin;
					st.fraction = ok && std::abs(range) > 1e-9 ? static_cast<float>(std::clamp((v - el.sourceMin) / range, 0.0, 1.0)) : 0.0f;
					st.alpha = ok ? 1.0f : 0.0f;
				} else if (const auto mv = MeterValueOf(CustomMeterId(el.path))) {
					st.fraction = mv->value;
					st.flashing = mv->flashing;
					st.alpha = mv->visible ? 1.0f : 0.0f;
				} else {
					st.alpha = 0.0f;  // nothing has set it yet
				}
				if (editMode && st.alpha <= 0.0f) {
					st.fraction = 0.6f;  // preview while arranging
					st.alpha = 1.0f;
				}
				customMeters.emplace(el.path, st);
			}
		}

		{
			std::scoped_lock lk{ g_piecesMutex };
			std::swap(g_pieces, pieces);
			g_shoutMeter = sm;
			g_breathMeter = bm;
			g_customMeters = std::move(customMeters);
		}

		if (a_dump) {
			DumpElements(a_movie, root);
		}
	}

	// ---- Vanilla VR HUD meshes -----------------------------------------------

	RE::NiNode* GetVrRoot()
	{
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!player) {
			return nullptr;
		}
		auto* vr = player->GetVRNodeData();
		return vr ? vr->PlayerWorldNode.get() : nullptr;
	}

	void DumpNodeTree(RE::NiAVObject* a_obj, int a_depth, int& a_lines)
	{
		constexpr int kMaxDepth = 12;
		constexpr int kMaxLines = 2000;
		if (!a_obj || a_depth > kMaxDepth || a_lines >= kMaxLines) {
			return;
		}
		++a_lines;
		const auto* rtti = a_obj->GetRTTI();
		logger::info("{}{} [{}]{}", std::string(static_cast<std::size_t>(a_depth) * 2, ' '),
			a_obj->name.empty() ? "(no name)" : a_obj->name.c_str(), rtti ? rtti->GetName() : "?",
			a_obj->GetAppCulled() ? " (hidden)" : "");
		if (auto* node = a_obj->AsNode()) {
			for (auto& child : node->GetChildren()) {
				DumpNodeTree(child.get(), a_depth + 1, a_lines);
			}
		}
	}

	RE::NiAVObject* FindNode(RE::NiNode* a_root, const std::string& a_path);  // below

	// Logs every node in the whole world scene graph whose name contains one
	// of a few HUD-ish words, with its path, for finding meshes that don't
	// live under PlayerWorldNode (the subtitle mesh, say).
	void SearchWorldForHudNodes(RE::NiAVObject* a_obj, const std::string& a_path, int a_depth, int& a_found)
	{
		if (!a_obj || a_depth > 40 || a_found > 200) {
			return;
		}
		std::string name = a_obj->name.empty() ? "(no name)" : a_obj->name.c_str();
		std::string lower = name;
		std::transform(lower.begin(), lower.end(), lower.begin(),
			[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		const std::string path = a_path.empty() ? name : a_path + "/" + name;
		for (const char* word : { "subtitle", "skyvr", "hud", "hmd", "dialogue", "worldspace", "world-space" }) {
			if (lower.find(word) != std::string::npos) {
				++a_found;
				logger::info("  {}{}", path, a_obj->GetAppCulled() ? " (hidden)" : "");
				break;
			}
		}
		if (auto* node = a_obj->AsNode()) {
			for (auto& child : node->GetChildren()) {
				SearchWorldForHudNodes(child.get(), path, a_depth + 1, a_found);
			}
		}
	}

	void DumpVrNodes()
	{
		auto* root = GetVrRoot();
		if (!root) {
			logger::info("VR node tree: player VR nodes not available");
			return;
		}
		logger::info("---- VR node tree (from PlayerWorldNode) ----");
		int lines = 0;
		DumpNodeTree(root, 0, lines);
		logger::info("---- end of VR node tree ({} nodes) ----", lines);

		// What each configured mesh path currently points at.
		{
			std::vector<VanillaMesh> meshes;
			{
				std::scoped_lock lk{ g_configMutex };
				meshes = g_config.vanillaMeshes;
			}
			logger::info("---- Vanilla mesh paths ----");
			for (const auto& m : meshes) {
				auto* obj = FindNode(root, m.node);
				if (!obj) {
					logger::info("  {}: not found", m.node);
					continue;
				}
				const auto* rtti = obj->GetRTTI();
				logger::info("  {}: \"{}\" [{}] parent \"{}\" scale={:.4f}{} ({})", m.node, obj->name.c_str(),
					rtti ? rtti->GetName() : "?", obj->parent ? obj->parent->name.c_str() : "?", obj->local.scale,
					obj->GetAppCulled() ? " culled" : "", m.hide ? "set to hide" : "left alone");
			}
		}

		if (auto* world = RE::Main::WorldRootNode()) {
			logger::info("---- HUD-like node names anywhere in the world scene graph ----");
			int found = 0;
			SearchWorldForHudNodes(world, "", 0, found);
			logger::info("---- end of search ({} found) ----", found);
		}
	}

	// Finds a node by path. Each "/" step picks a direct child of the
	// previous node; the first step is searched for anywhere in the tree.
	// A step can be:
	//   Name            a node with that name
	//   NameA|NameB     either name (for mods that rename a vanilla mesh)
	//   @node           the first child that is a node
	//   @geometry       the first child that is a mesh (geometry)
	// For example "UprightHmdNode/skyVR_HMD_info.nif|skyVR_HUD01/@geometry"
	// finds the info panel's mesh with vanilla's file or with a replacement
	// that renamed it.
	RE::NiAVObject* FindNode(RE::NiNode* a_root, const std::string& a_path)
	{
		auto split = [](const std::string& a_text, char a_sep) {
			std::vector<std::string> out;
			std::size_t              start = 0;
			while (true) {
				const auto pos = a_text.find(a_sep, start);
				out.push_back(a_text.substr(start, pos == std::string::npos ? std::string::npos : pos - start));
				if (pos == std::string::npos) {
					break;
				}
				start = pos + 1;
			}
			return out;
		};

		RE::NiAVObject* current = nullptr;
		bool            first = true;
		for (const auto& step : split(a_path, '/')) {
			RE::NiAVObject* found = nullptr;
			if (first) {
				for (const auto& name : split(step, '|')) {
					if (!name.empty() && name[0] != '@') {
						found = a_root->GetObjectByName(RE::BSFixedString(name.c_str()));
					}
					if (found) {
						break;
					}
				}
				first = false;
			} else {
				auto* node = current ? current->AsNode() : nullptr;
				if (!node) {
					return nullptr;
				}
				for (auto& child : node->GetChildren()) {
					if (!child) {
						continue;
					}
					if (step == "@node") {
						if (child->AsNode()) {
							found = child.get();
						}
					} else if (step == "@geometry") {
						if (child->AsGeometry()) {
							found = child.get();
						}
					} else {
						for (const auto& name : split(step, '|')) {
							if (child->name == name.c_str()) {
								found = child.get();
								break;
							}
						}
					}
					if (found) {
						break;
					}
				}
			}
			if (!found) {
				return nullptr;
			}
			current = found;
		}
		return current;
	}

	// Hides the configured vanilla nodes, every frame because the game can
	// show them again. Nodes taken off the list are shown again once.
	// HUD mods like VR HUD UI Reworked give the vanilla HUD's nodes new names
	// (all four become "skyVR_HUD01"). VRIK, and possibly the game, look the
	// compass up by its vanilla name, so this puts vanilla's names back on
	// the two container nodes. The meshes inside are called skyVR_HUD01 in
	// vanilla too, so those are left alone.
	void RestoreVanillaNodeNames(RE::NiNode* a_root)
	{
		auto* upright = a_root->GetObjectByName(RE::BSFixedString("UprightHmdNode"));
		auto* uprightNode = upright ? upright->AsNode() : nullptr;
		if (!uprightNode) {
			return;
		}
		for (auto& child : uprightNode->GetChildren()) {
			auto* info = child ? child->AsNode() : nullptr;
			if (!info || !(info->name == "skyVR_HUD01")) {
				continue;
			}
			info->name = RE::BSFixedString("skyVR_HMD_info.nif");
			logger::info("Renamed the HUD mod's info panel node back to skyVR_HMD_info.nif");
			for (auto& inner : info->GetChildren()) {
				auto* compass = inner ? inner->AsNode() : nullptr;
				if (compass && compass->name == "skyVR_HUD01") {
					compass->name = RE::BSFixedString("skyVR_HMD_Compass.nif");
					logger::info("Renamed the HUD mod's compass node back to skyVR_HMD_Compass.nif");
				}
			}
		}
	}

	// Hides the configured vanilla meshes by shrinking them to nothing. Not
	// by culling them: if every mesh showing the HUD is culled, the game
	// stops drawing the HUD into its texture, and our copy freezes on the
	// last frame it drew. A shrunken mesh still counts as visible, so the
	// HUD keeps updating, and nothing else touches a HUD mesh's scale. The
	// original scale is put back when a mesh comes off the list.
	bool HudCanShow();  // below, with the helper clients

	std::atomic<bool> g_trimInfoPanel{ false };  // show only the info panel's subtitles (the render thread applies it)
	std::atomic<bool> g_hudGatedOff{ false };    // hidden by "activeWhen" (another mod's state), fully faded out

	// Where the kept subtitles panel sits in its mesh (its own coordinates),
	// measured when the info panel is trimmed, for resizing and moving it.
	struct SubtitlePanelGeometry
	{
		RE::NiAVObject* mesh = nullptr;  // the trimmed mesh (compared, never used, from the UI side)
		RE::NiPoint3    center;
		float           height = 0.0f;  // along the mesh's up axis (Z)
	};
	std::mutex            g_subtitleGeomMutex;
	SubtitlePanelGeometry g_subtitleGeom;  // guarded by g_subtitleGeomMutex

	void ApplyVanillaHiding()
	{
		auto* root = GetVrRoot();
		if (!root) {
			return;
		}

		// Only hide vanilla meshes while our HUD can actually be seen. If
		// ImGui VR Helper is missing or not connected, the vanilla HUD stays,
		// so players are never left with no HUD at all.
		// The same while "activeWhen" (another mod's state, such as the visor
		// being up) hides our HUD: the vanilla HUD comes back, untrimmed, once
		// ours has finished fading out, and goes again as ours appears.
		const auto               cfg = ConfigSnapshot();
		const bool canShow = HudCanShow() && !(g_hudGatedOff.load() && !cfg->activeWhen.empty());
		const bool               restoreNames = cfg->restoreVanillaNodeNames;
		std::vector<std::string> names;
		bool keepSubtitles = false;
		for (const auto& m : cfg->vanillaMeshes) {
			if (m.hideWhile == kKeepSubtitles) {
				keepSubtitles = canShow;  // trimmed, not hidden: see TrimInfoPanel
				continue;
			}
			const bool hide = m.hideWhile.empty() ? m.hide : StateRefOn(m.hideWhile);
			if (hide && canShow) {
				names.push_back(m.node);
			}
		}
		g_trimInfoPanel = keepSubtitles;



		// Finding nodes searches the VR scene tree (hundreds of nodes), so
		// found nodes are kept, and searched for again only every couple of
		// seconds or when one has been detached (the game reloaded it). The
		// renaming only needs doing at the same times.
		static std::unordered_map<std::string, RE::NiPointer<RE::NiAVObject>> nodeCache;
		static std::uint64_t                                                 frameNumber = 0;
		static std::size_t                                                   evictCursor = 0;
		++frameNumber;
		// The renaming runs every 120 frames, offset from the widget scan.
		if (frameNumber % 120 == 15 && restoreNames) {
			RestoreVanillaNodeNames(root);
		}
		// Every 8th frame, one cached node is dropped and found afresh, so the
		// cache stays current without a whole search landing in one frame.
		if (frameNumber % 8 == 0 && !nodeCache.empty()) {
			nodeCache.erase(std::next(nodeCache.begin(), static_cast<std::ptrdiff_t>(evictCursor++ % nodeCache.size())));
		}
		auto findNode = [&](const std::string& a_path) -> RE::NiAVObject* {
			if (auto it = nodeCache.find(a_path); it != nodeCache.end()) {
				if (it->second && it->second->parent) {
					return it->second.get();
				}
				nodeCache.erase(it);  // detached: look again
			}
			auto* found = FindNode(root, a_path);
			if (found) {
				nodeCache.emplace(a_path, RE::NiPointer<RE::NiAVObject>(found));
			}
			return found;
		};

		// The kept subtitles' size and height: the trimmed mesh's own
		// transform is adjusted so it grows or shrinks around the subtitles'
		// center and moves along its up axis. Its original transform is
		// remembered and put back when no longer needed.
		{
			static RE::NiPointer<RE::NiAVObject> adjusted;
			static RE::NiTransform               saved;
			SubtitlePanelGeometry                geom;
			{
				std::scoped_lock lk{ g_subtitleGeomMutex };
				geom = g_subtitleGeom;
			}
			auto*      info = findNode("UprightHmdNode/skyVR_HMD_info.nif|skyVR_HUD01/@geometry");
			const bool wanted = keepSubtitles && info && geom.mesh == info && geom.height > 0.0f &&
			                    (cfg->keptSubtitleScale != 1.0f || cfg->keptSubtitleOffset != 0.0f);
			if (adjusted && (!wanted || adjusted.get() != info)) {
				adjusted->local = saved;  // put it back
				adjusted.reset();
			}
			if (wanted) {
				if (!adjusted) {
					saved = info->local;
					adjusted.reset(info);
				}
				const float        s = cfg->keptSubtitleScale;
				const RE::NiPoint3 shift{ geom.center.x * (1.0f - s), geom.center.y * (1.0f - s),
					geom.center.z * (1.0f - s) + cfg->keptSubtitleOffset * geom.height };
				info->local.rotate = saved.rotate;
				info->local.scale = saved.scale * s;
				info->local.translate = saved.translate + (saved.rotate * shift) * saved.scale;
			}
		}

		constexpr float kHiddenScale = 0.0001f;
		static std::unordered_map<std::string, float> originalScale;  // path -> scale before we hid it

		// Meshes we hid that are no longer meant to be hidden: put back once.
		for (auto it = originalScale.begin(); it != originalScale.end();) {
			if (std::find(names.begin(), names.end(), it->first) != names.end()) {
				++it;
				continue;
			}
			if (auto* obj = findNode(it->first)) {
				obj->local.scale = it->second;
			}
			it = originalScale.erase(it);
		}

		// Whether the vanilla info panel (the part that shows the HUD movie as
		// it is) is hidden right now: mod widgets may only be moved then.
		constexpr const char* kInfoPanel = "UprightHmdNode/skyVR_HMD_info.nif|skyVR_HUD01/@geometry";
		g_infoPanelHidden = cfg->moveModWidgets &&
		                    (keepSubtitles || std::find(names.begin(), names.end(), kInfoPanel) != names.end()) &&
		                    findNode(kInfoPanel);

		static std::unordered_map<std::string, bool> warned;
		for (const auto& name : names) {
			auto* obj = findNode(name);
			if (!obj) {
				if (!warned[name]) {
					warned[name] = true;
					logger::warn("Vanilla mesh not found (yet): {}", name);
				}
				continue;
			}

			auto [it, firstTime] = originalScale.try_emplace(name, obj->local.scale);
			if (firstTime) {
				logger::info("Hiding vanilla mesh {} (\"{}\")", name, obj->name.c_str());
			}
			if (obj->local.scale != kHiddenScale) {
				// If the game reloaded the mesh, remember its fresh scale.
				if (obj->local.scale > kHiddenScale * 2.0f) {
					it->second = obj->local.scale;
				}
				obj->local.scale = kHiddenScale;
			}
		}
	}

	std::atomic<bool> g_reloadRequested{ false };
	std::atomic<bool> g_dumpRequested{ false };
	std::atomic<bool> g_meshDumpRequested{ false };  // DIAGNOSTIC: log the vanilla meshes' panels (render thread)
	std::atomic<bool> g_panelDirty{ true };

	// Planes another plugin has taken over for a while (HMDHUD_API.h), e.g. a
	// visor mod bringing the HUD closer while the visor is down.
	struct PlaneOverrideState
	{
		std::string owner;       // its SKSE plugin name; empty when not overridden
		float       depth = 0.0f;  // 0 or less: not overridden
		float       coverage = 0.0f;
	};
	std::mutex                                       g_overrideMutex;
	std::array<PlaneOverrideState, kPlaneCount>      g_planeOverrides;  // guarded by g_overrideMutex

	PlaneOverrideState PlaneOverrideOf(std::size_t a_plane)
	{
		std::scoped_lock lk{ g_overrideMutex };
		return g_planeOverrides[a_plane];
	}

	// ImGui VR Helper's own plane distance and size, used for planes the
	// player hasn't set (0 = "the helper's setting"), so animations know the
	// actual starting point. Read once from the helper's settings file.
	std::pair<float, float> HelperPlaneDefaults()
	{
		static std::optional<std::pair<float, float>> cached;
		if (cached) {
			return *cached;
		}
		float depth = 1.0f, coverage = 0.5f;
		for (const char* path : { "Data/SKSE/Plugins/ImGuiVRHelper.toml", "Data/SKSE/Plugins/ImGuiVRHelper/ImGuiVRHelper.toml" }) {
			std::ifstream in(path);
			if (!in) {
				continue;
			}
			std::string line;
			while (std::getline(in, line)) {
				auto value = [&](const char* a_key, float& a_out) {
					if (line.rfind(a_key, 0) == 0) {
						const auto eq = line.find('=');
						if (eq != std::string::npos) {
							try {
								a_out = std::stof(line.substr(eq + 1));
							} catch (const std::exception&) {
							}
						}
					}
				};
				value("hudDepth", depth);
				value("hudCoverage", coverage);
			}
			break;
		}
		cached = { depth, coverage };
		return *cached;
	}

	// A plane moving between the player's settings and a mod's override.
	struct PlaneTransition
	{
		bool                                  active = false;
		std::uint32_t                         type = HMDHUD::kAnimNone;
		float                                 duration = 0.0f;
		std::chrono::steady_clock::time_point start;
		float                                 fromDepth = 1.0f, fromCoverage = 0.5f;
		float                                 toDepth = 1.0f, toCoverage = 0.5f;
		bool                                  skipOut = false;      // skip the half before the move (fade, flicker)
		bool                                  skipIn = false;       // skip the half after it
		bool                                  holdVisible = false;  // keep the HUD showing through the half before the move
	};
	std::array<PlaneTransition, kPlaneCount> g_transitions;  // guarded by g_overrideMutex
	std::array<float, kPlaneCount>           g_shownDepth{};  // where each plane is right now (0 = not drawn yet); guarded by g_overrideMutex
	std::array<float, kPlaneCount>           g_shownCoverage{};

	// The player's own setting for a plane, as actual numbers.
	std::pair<float, float> PlayerPlane(const PlaneConfig& a_plane)
	{
		const auto [dd, dc] = HelperPlaneDefaults();
		return { a_plane.depthMeters > 0.0f ? a_plane.depthMeters : dd, a_plane.coverage > 0.0f ? a_plane.coverage : dc };
	}

	// Starts a plane moving to a_to (call with g_overrideMutex held).
	void StartTransitionLocked(std::size_t a_plane, float a_toDepth, float a_toCoverage, std::uint32_t a_type, float a_duration,
		bool a_releasing, const PlaneConfig& a_player, bool a_gated)
	{
		const auto [pd, pc] = PlayerPlane(a_player);
		auto&      t = g_transitions[a_plane];
		t.active = true;
		t.type = a_type <= HMDHUD::kAnimFlicker ? a_type : HMDHUD::kAnimNone;
		t.duration = std::clamp(a_duration, 0.0f, 10.0f);
		t.start = std::chrono::steady_clock::now();
		t.fromDepth = g_shownDepth[a_plane] > 0.0f ? g_shownDepth[a_plane] : pd;
		t.fromCoverage = g_shownCoverage[a_plane] > 0.0f ? g_shownCoverage[a_plane] : pc;
		t.toDepth = a_toDepth;
		t.toCoverage = a_toCoverage;
		// When the HUD only shows while a mod's condition is on, fade and
		// flicker skip the half at the player's own distance.
		const bool fadeLike = t.type == HMDHUD::kAnimFade || t.type == HMDHUD::kAnimFlicker;
		t.skipOut = fadeLike && a_gated && !a_releasing;
		t.skipIn = fadeLike && a_gated && a_releasing;
		t.holdVisible = fadeLike && a_gated && a_releasing;
	}

	// The flicker, after the move: a few quick flashes (each ramping over a
	// frame or so, like a tube striking) before it holds steady. Returns the
	// opacity a_t seconds in, and whether it's finished.
	float FlickerAlpha(float a_t, bool& a_done)
	{
		struct Step
		{
			float seconds, level;
		};
		static constexpr Step kSteps[] = { { 0.05f, 0.0f }, { 0.04f, 0.6f }, { 0.08f, 0.0f }, { 0.03f, 0.8f }, { 0.10f, 0.0f },
			{ 0.05f, 0.7f }, { 0.04f, 0.0f }, { 0.08f, 1.0f }, { 0.03f, 0.35f } };
		constexpr float kRamp = 0.016f;
		float           begin = 0.0f;
		float           previous = 0.0f;
		for (const auto& s : kSteps) {
			if (a_t < begin + s.seconds) {
				const float r = std::clamp((a_t - begin) / kRamp, 0.0f, 1.0f);
				a_done = false;
				return previous + (s.level - previous) * r;
			}
			begin += s.seconds;
			previous = s.level;
		}
		a_done = a_t >= begin + kRamp;
		return previous + (1.0f - previous) * std::clamp((a_t - begin) / kRamp, 0.0f, 1.0f);
	}

	// Where a plane is this frame, how visible, and whether it must stay
	// shown through a fade-out even though its condition is off.
	struct PlaneNow
	{
		float depth = 1.0f, coverage = 0.5f, alpha = 1.0f;
		bool  holdVisible = false;
	};

	PlaneNow EvaluatePlane(std::size_t a_plane, const PlaneConfig& a_player)
	{
		std::scoped_lock lk{ g_overrideMutex };
		const auto [pd, pc] = PlayerPlane(a_player);
		const auto& o = g_planeOverrides[a_plane];
		PlaneNow    now;
		now.depth = o.depth > 0.0f ? o.depth : pd;
		now.coverage = o.coverage > 0.0f ? o.coverage : pc;

		auto& t = g_transitions[a_plane];
		if (t.active) {
			const float elapsed = std::chrono::duration<float>(std::chrono::steady_clock::now() - t.start).count();
			bool        done = false;
			auto        at = [&](float a_f) {
                now.depth = t.fromDepth + (t.toDepth - t.fromDepth) * a_f;
                now.coverage = t.fromCoverage + (t.toCoverage - t.fromCoverage) * a_f;
			};
			switch (t.type) {
			case HMDHUD::kAnimSlide:
				{
					const float f = t.duration > 0.0f ? std::clamp(elapsed / t.duration, 0.0f, 1.0f) : 1.0f;
					at(f * f * (3.0f - 2.0f * f));  // eases in and out
					done = f >= 1.0f;
					break;
				}
			case HMDHUD::kAnimFade:
			case HMDHUD::kAnimFlicker:
				{
					const bool  flicker = t.type == HMDHUD::kAnimFlicker;
					const float outTime = flicker ? 0.5f : (std::max)(0.01f, t.duration * 0.5f);
					if (!t.skipOut && elapsed < outTime) {
						at(0.0f);
						now.alpha = 1.0f - elapsed / outTime;
						now.holdVisible = t.holdVisible;
					} else {
						at(1.0f);
						const float in = elapsed - (t.skipOut ? 0.0f : outTime);
						if (t.skipIn) {
							now.alpha = 0.0f;
							done = true;
						} else if (flicker) {
							now.alpha = FlickerAlpha(in, done);
						} else {
							const float inTime = (std::max)(0.01f, t.duration * 0.5f);
							now.alpha = std::clamp(in / inTime, 0.0f, 1.0f);
							done = in >= inTime;
						}
					}
					break;
				}
			default:
				at(1.0f);
				done = true;
				break;
			}
			if (done) {
				t.active = false;
			}
		}
		g_shownDepth[a_plane] = now.depth;
		g_shownCoverage[a_plane] = now.coverage;
		return now;
	}

	// A plugin's name as players know it: its settings-family label if it's
	// a member, else its plugin name.
	std::string FriendlyPluginName(const std::string& a_id)
	{
		for (const auto& m : Family()) {
			if (m.id == a_id) {
				return m.label;
			}
		}
		return a_id;
	}

	// Hook on the HUD menu's AdvanceMovie. The game calls it every frame to
	// run the HUD's ActionScript, then draws the movie. Reading the element
	// boxes right after the original means they match what gets drawn.
	struct HUDAdvanceHook
	{
		static void thunk(RE::IMenu* a_this, float a_interval, std::uint32_t a_currentTime)
		{
			func(a_this, a_interval, a_currentTime);
			// The game runs this on whichever of its worker threads is free, so
			// it's serialized: the update keeps state between frames.
			static std::mutex updateLock;
			std::scoped_lock  lk{ updateLock };

			static bool loggedFirstCall = false;
			if (!loggedFirstCall) {
				loggedFirstCall = true;
				logger::info("HUD AdvanceMovie hook active");
			}

			// (No reload while a write of ours is under way: try again next frame.)
			if (g_userWrites.load() == 0 && g_reloadRequested.exchange(false)) {
				LoadConfig();
				g_panelDirty = true;
				g_layoutChanged = true;
			}
			const bool dump = g_dumpRequested.exchange(false);
			if (a_this && a_this->uiMovie) {
				UpdatePieces(a_this->uiMovie.get(), dump);
			}
			ApplyVanillaHiding();
			if (dump) {
				DumpVrNodes();
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	void InstallHudHook()
	{
		// IMenu::AdvanceMovie is virtual function 5.
		REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_HUDMenu[0] };
		HUDAdvanceHook::func = vtbl.write_vfunc(0x5, HUDAdvanceHook::thunk);
		logger::info("HUD AdvanceMovie hook installed");
	}

	// ---- Debug keys ---------------------------------------------------------

	// Whether a key was just pressed (with Shift held, if a_shift), while the
	// game's window is in front: GetAsyncKeyState sees keys pressed in
	// other programs too.
	bool KeyPressed(int a_vk, bool& a_wasDown, bool a_shift = false)
	{
		if (a_vk <= 0) {
			a_wasDown = false;
			return false;  // no key set
		}
		const bool down = (GetAsyncKeyState(a_vk) & 0x8000) != 0;
		const bool pressed = down && !a_wasDown;
		a_wasDown = down;
		if (!pressed) {
			return false;
		}
		DWORD foregroundProcess = 0;
		GetWindowThreadProcessId(GetForegroundWindow(), &foregroundProcess);
		if (foregroundProcess != GetCurrentProcessId()) {
			return false;
		}
		return !a_shift || (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
	}

	// A key's name for the settings window: "Shift+F10", say.
	std::string KeyName(int a_vk, bool a_shift)
	{
		std::string name;
		if (a_vk >= VK_F1 && a_vk <= VK_F24) {
			name = "F" + std::to_string(a_vk - VK_F1 + 1);
		} else if ((a_vk >= '0' && a_vk <= '9') || (a_vk >= 'A' && a_vk <= 'Z')) {
			name = std::string(1, static_cast<char>(a_vk));
		} else {
			name = "key " + std::to_string(a_vk);
		}
		return a_shift ? "Shift+" + name : name;
	}

	// ---- ImGui VR Helper clients --------------------------------------------

	// One HUD-mode client per plane, each with its own distance and size.
	std::array<ImGuiVRHelperPluginAPI::Client, kPlaneCount> g_planes;

	// Whether our HUD can be seen at all: ImGui VR Helper is installed and our
	// main plane is connected to it.
	bool HudCanShow()
	{
		return g_planes[0].IsConnected();
	}
	std::array<ImGuiContext*, kPlaneCount>                   g_planeCtx{};
	constexpr const char* kPlaneClientNames[kPlaneCount] = { "SkyrimVR-HMD_HUD", "SkyrimVR-HMD_HUD (second plane)" };

	// Each helper HUD panel is 3840x2160 pixels but is shown filling a
	// roughly square view, so HUD fractions map straight onto the panel.
	constexpr ImVec2 kHudSize{ 3840.0f, 2160.0f };

	ImVec2 ToPanel(double a_x, double a_y)
	{
		return ImVec2(static_cast<float>(a_x) * kHudSize.x, static_cast<float>(a_y) * kHudSize.y);
	}

	// A copy of the SDK's Client::RenderHud with a fix (see the CmdLists
	// check below) and some logging. Private ImGui context per plane, draw,
	// then render into that plane's panel.
	void RenderHudInstrumented(ImGuiVRHelperPluginAPI::Client& a_client, ImGuiContext*& g_hudCtx,
		ID3D11Device* a_device, ID3D11DeviceContext* a_ctx, const std::function<void()>& a_draw)
	{
		static std::uint64_t frame = 0;
		++frame;
		const bool logThis = frame <= 3;

		auto* api = ImGuiVRHelperPluginAPI::GetImGuiVRHelperInterface001();
		if (!api) {
			return;
		}

		ImGuiContext* prev = ImGui::GetCurrentContext();

		if (!g_hudCtx) {
			g_hudCtx = ImGui::CreateContext();
			ImGui::SetCurrentContext(g_hudCtx);
			ImGuiIO& io = ImGui::GetIO();
			io.IniFilename = nullptr;
			io.LogFilename = nullptr;
			const bool ok = ImGui_ImplDX11_Init(a_device, a_ctx);
			logger::info("ImGui {} context created; DX11 backend init {}", IMGUI_VERSION, ok ? "ok" : "FAILED");
			if (!ok) {
				ImGui::DestroyContext(g_hudCtx);
				g_hudCtx = nullptr;
				ImGui::SetCurrentContext(prev);
				return;
			}
		}

		ImGuiVRHelperPluginAPI::PanelHandle panel{};
		if (!api->GetPanel(a_client.Id(), &panel) || !panel.rtv) {
			if (logThis) {
				logger::warn("frame {}: GetPanel failed", frame);
			}
			ImGui::SetCurrentContext(prev);
			return;
		}

		ImGui::SetCurrentContext(g_hudCtx);
		ImGuiIO& io = ImGui::GetIO();
		io.DisplaySize = kHudSize;
		io.DisplayFramebufferScale = ImVec2(static_cast<float>(panel.width) / kHudSize.x,
			static_cast<float>(panel.height) / kHudSize.y);
		io.DeltaTime = 1.0f / 60.0f;

		ImGui_ImplDX11_NewFrame();
		ImGui::NewFrame();
		a_draw();
		ImGui::Render();

		ImDrawData* dd = ImGui::GetDrawData();
		if (logThis) {
			logger::info("frame {}: panel {}x{} rtv={} | drawData valid={} lists={} vtx={} idx={}",
				frame, panel.width, panel.height, static_cast<void*>(panel.rtv),
				dd ? dd->Valid : false, dd ? dd->CmdLists.Size : -1,
				dd ? dd->TotalVtxCount : -1, dd ? dd->TotalIdxCount : -1);
		}

		// Check the CmdLists vector itself, not CmdListsCount: with newer ImGui
		// (1.92.9 here) CmdListsCount stays 0 even when there is something to
		// draw, which made the SDK's RenderHud skip rendering entirely.
		if (dd && dd->Valid && dd->CmdLists.Size > 0) {
			ID3D11RenderTargetView* prevRTV = nullptr;
			ID3D11DepthStencilView* prevDSV = nullptr;
			a_ctx->OMGetRenderTargets(1, &prevRTV, &prevDSV);
			D3D11_VIEWPORT prevViewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
			UINT           prevViewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
			a_ctx->RSGetViewports(&prevViewportCount, prevViewports);

			D3D11_VIEWPORT vp{};
			vp.Width = static_cast<float>(panel.width);
			vp.Height = static_cast<float>(panel.height);
			vp.MaxDepth = 1.0f;
			a_ctx->RSSetViewports(1, &vp);

			ID3D11RenderTargetView* rtv = panel.rtv;
			a_ctx->OMSetRenderTargets(1, &rtv, nullptr);
			const float clear[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
			a_ctx->ClearRenderTargetView(rtv, clear);

			ImGui_ImplDX11_RenderDrawData(dd);

			if (logThis && dd->Textures) {
				for (ImTextureData* tex : *dd->Textures) {
					logger::info("  texture {}x{} status={} texID={}", tex->Width, tex->Height,
						static_cast<int>(tex->Status), static_cast<std::uint64_t>(tex->GetTexID()));
				}
			}

			a_ctx->OMSetRenderTargets(1, &prevRTV, prevDSV);
			if (prevViewportCount > 0) {
				a_ctx->RSSetViewports(prevViewportCount, prevViewports);
			}
			if (prevRTV) {
				prevRTV->Release();
			}
			if (prevDSV) {
				prevDSV->Release();
			}
		}

		ImGui::SetCurrentContext(prev);
	}


	// Our crosshair, drawn to fill its box (a and b are the box's corners on
	// the panel).
	//
	// Panel pixels aren't square on screen: a horizontal panel pixel looks
	// narrower than a vertical one. Lines drawn straight onto the panel would
	// look thicker going across than going up and down. So the crosshair is
	// drawn in even on-screen units (where a pixel is the same size both
	// ways), and its vertices are then stretched sideways onto the panel.
	// Line widths stay even however the box is shaped, and changing the
	// width or height only stretches the shape, never its lines.
	void DrawCrosshair(ImDrawList* a_dl, ImVec2 a, ImVec2 b, int a_style, float a_opacity)
	{
		// On a Quest 3, a box of equal width and height (as fractions of the
		// plane) looks 0.023 / 0.021 times wider than tall: that's how the
		// plane maps onto the view. kRoundness narrows the crosshair by that
		// much so equal settings give a round circle, and kStretch (panel
		// pixels per on-screen unit, sideways) uses the same true shape so
		// line widths stay even.
		constexpr float kAspect = kHudSize.x / kHudSize.y;
		constexpr float kRoundness = 0.021f / 0.023f;
		constexpr float kStretch = kAspect * kRoundness;

		const ImVec2 c((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
		const float  rx = (b.x - a.x) * 0.5f / kStretch * kRoundness;  // half-sizes in on-screen units
		const float  ry = (b.y - a.y) * 0.5f;
		const float  r = (std::min)(rx, ry);               // for line widths, the same both ways
		const float  al = a_opacity;
		const ImU32  light = IM_COL32(205, 205, 205, static_cast<int>(al * 240.0f));
		const ImU32  dark = IM_COL32(70, 70, 70, static_cast<int>(al * 230.0f));

		const int first = a_dl->VtxBuffer.Size;  // the crosshair's vertices start here

		if (a_style == 1) {
			// A white ring with a dark outline, filling the box.
			const float  w = (std::max)(2.0f, r * 0.075f);
			const float  edge = (std::max)(2.0f, r * 0.055f);
			const ImVec2 radius(rx - w * 0.5f - edge, ry - w * 0.5f - edge);
			a_dl->AddEllipse(c, radius, dark, 0.0f, 64, w + edge * 2.0f);
			a_dl->AddEllipse(c, radius, IM_COL32(255, 255, 255, static_cast<int>(al * 245.0f)), 0.0f, 64, w);
		} else {
			// The vanilla-style star: four slender kite-shaped arms around a
			// small gap, the up and down ones a little longer, light gray
			// with a dark edge. Arm lengths follow the box; arm widths stay
			// even, so stretching the box doesn't fatten any arm.
			const float edge = (std::max)(1.5f, r * 0.042f);
			struct Arm
			{
				float ux, uy, length;
			};
			for (const Arm arm : { Arm{ 0, -1, 0.93f }, Arm{ 0, 1, 0.93f }, Arm{ -1, 0, 0.79f }, Arm{ 1, 0, 0.79f } }) {
				const float  reach = arm.ux != 0.0f ? rx : ry;  // along the arm
				const float  inner = reach * 0.15f;
				const float  waist = reach * 0.37f;
				const float  outer = reach * arm.length;
				const float  half = r * 0.093f;  // across the arm
				const float  nx = -arm.uy;
				const float  ny = arm.ux;
				const ImVec2 pts[4] = {
					ImVec2(c.x + arm.ux * inner, c.y + arm.uy * inner),
					ImVec2(c.x + arm.ux * waist + nx * half, c.y + arm.uy * waist + ny * half),
					ImVec2(c.x + arm.ux * outer, c.y + arm.uy * outer),
					ImVec2(c.x + arm.ux * waist - nx * half, c.y + arm.uy * waist - ny * half),
				};
				a_dl->AddConvexPolyFilled(pts, 4, light);
				a_dl->AddPolyline(pts, 4, dark, ImDrawFlags_Closed, edge);
			}
		}

		// Stretch everything just drawn sideways from on-screen units onto the panel.
		for (int i = first; i < a_dl->VtxBuffer.Size; ++i) {
			auto& v = a_dl->VtxBuffer[i];
			v.pos.x = c.x + (v.pos.x - c.x) * kStretch;
		}
	}

	// The vanilla-style meter (shout and breath), drawn after a tracing of
	// the vanilla stamina bar's end:
	//   - a dark, see-through track behind the colored fill;
	//   - a light gray outline around the track whose ends run out into an
	//     arrow point (an outer chevron);
	//   - at each end, an "arrow" shape (a pentagon with a flat side facing
	//     the fill) overlapping that chevron, its flat side almost touching
	//     the fill, with a small see-through triangle left inside;
	//   - every light line has a soft black edge around it, and nothing has
	//     hard edges.
	// It's drawn in even on-screen units and then stretched sideways onto
	// the panel (whose pixels look narrower than they're tall), like the
	// crosshair, so lines are the same weight in every direction.
	// Every number defining the meter's look, matched by eye to the vanilla
	// bars side by side in the headset. Sizes marked "x body" are multiples
	// of the body's height; "x line" are multiples of the light line's width.
	struct MeterTune
	{
		std::array<float, 3> line{ 0.388f, 0.388f, 0.388f };  // the light lines
		std::array<float, 3> dark{ 0.090f, 0.090f, 0.090f };  // everything dark: the track and all edging
		float frameOpacity = 0.62f;  // the whole finished frame's opacity (the fill has its own)

		float bodyHeight = 0.72f;    // body height, as a fraction of the meter's box
		float lineWidth = 0.092f;    // light line width (x body)
		float arrowLineWidth = 1.0f; // the arrows' line width (x line)
		float tipLength = 0.65f;     // outer point length (x body)

		float arrowTipX = 0.67f;     // arrow point: distance out from the body's end (x body)
		float arrowCornerX = 0.05f;  // arrow's upper/lower corners: distance out from the body's end (x body)
		float arrowCornerY = 0.465f; // ... and up/down from the middle (x body)
		float arrowFlatX = 0.33f;    // arrow's flat side: distance in from the body's end (x body)
		float arrowFlatH = 0.21f;    // ... and how far up/down it reaches from the middle (x body)
		float arrowShiftX = 0.33f;   // slides the whole arrow outwards, away from the bar's middle (x body)

		float fillStartX = 0.11f;    // where the fill starts, in from the body's end (x body)
		float fillInsetY = 1.3f;     // gap between the outline and the fill, top and bottom (x line)

		float edgeOuter = 4.1f;      // dark edging around both light lines (x line)
		float edgeInner = 1.9f;      // thin dark line around the outline, showing where it crosses an arrow (x line)
		float softWidth = 1.5f;      // light lines' soft pass width (x line)
		float softAlpha = 0.18f;
		float lineAlpha = 1.0f;      // light lines' main pass opacity, over the dark beneath

		float fillBand = 0.31f;      // fill's bright band, down from the fill's top (fraction)
		float sheenY = 0.45f;        // the sheen's bottom (its brightest edge), down from the fill's top (fraction)
		float sheenHeight = 0.30f;   // how far the sheen fades upwards from there (fraction of the fill's height)
		float sheenAlpha = 1.0f;     // the sheen's opacity at its bottom edge
	};
	const MeterTune g_meterTune{};

	// Whole-frame opacity. The frame's layers are drawn fully opaque on top
	// of each other, so nothing shows through from a lower layer. A callback
	// then scales everything already drawn in the frame's area (color and
	// alpha alike, since the panel holds premultiplied color) by the frame's
	// opacity, so the finished frame fades as one piece. The fill is drawn
	// after that, at its own opacity.
	ID3D11DeviceContext* g_drawCtx = nullptr;  // set while a plane is being rendered
	ID3D11BlendState*    g_scaleBlend = nullptr;

	void ScaleDrawnByOpacity(const ImDrawList*, const ImDrawCmd* a_cmd)
	{
		if (!g_drawCtx || !a_cmd->UserCallbackData) {
			return;
		}
		if (!g_scaleBlend) {
			ID3D11Device* device = nullptr;
			g_drawCtx->GetDevice(&device);
			if (!device) {
				return;
			}
			D3D11_BLEND_DESC desc{};
			auto&            rt = desc.RenderTarget[0];
			rt.BlendEnable = TRUE;
			rt.SrcBlend = D3D11_BLEND_ZERO;  // what's drawn now adds nothing...
			rt.DestBlend = D3D11_BLEND_BLEND_FACTOR;  // ...it only scales what's there
			rt.BlendOp = D3D11_BLEND_OP_ADD;
			rt.SrcBlendAlpha = D3D11_BLEND_ZERO;
			rt.DestBlendAlpha = D3D11_BLEND_BLEND_FACTOR;
			rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
			rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
			device->CreateBlendState(&desc, &g_scaleBlend);
			device->Release();
			if (!g_scaleBlend) {
				return;
			}
		}
		const float g = *static_cast<const float*>(a_cmd->UserCallbackData);
		const float factor[4] = { g, g, g, g };
		g_drawCtx->OMSetBlendState(g_scaleBlend, factor, 0xFFFFFFFF);
	}

	// How a meter fills and what its frame looks like, beyond the shared look.
	struct MeterOptions
	{
		int                         fillFrom = 0;          // 0 from the left, 1 from the right, 2 from the middle out
		bool                        frameFlashes = false;  // the frame flashes with the fill (the shout meter)
		const std::array<float, 3>* frameLine = nullptr;   // the light lines' color, if not vanilla gray
		int                         ticks = 0;             // divisions marked on the bar
	};

	void DrawShoutMeterVanilla(ImDrawList* a_dl, ImVec2 a, ImVec2 b, float a_fraction, float a_alpha, float a_bright,
		bool a_flashing, const std::array<float, 3>& a_color, const MeterOptions& a_opt, bool a_empty)
	{
		// The whole frame flashes when the breath meter is empty, and with
		// the fill when the shout meter flashes (shouting too early). The
		// breath meter running low flashes only its fill.
		const bool frameFlashes = a_empty || (a_flashing && a_opt.frameFlashes);
		constexpr float kAspect = kHudSize.x / kHudSize.y;  // panel pixels per on-screen unit, sideways
		auto rgba = [&](float r, float g, float bl, float al) {
			return IM_COL32(static_cast<int>(std::clamp(r, 0.0f, 1.0f) * 255.0f),
				static_cast<int>(std::clamp(g, 0.0f, 1.0f) * 255.0f),
				static_cast<int>(std::clamp(bl, 0.0f, 1.0f) * 255.0f),
				static_cast<int>(std::clamp(al, 0.0f, 1.0f) * 255.0f));
		};

		const MeterTune& m = g_meterTune;
		auto opaque = [&](const std::array<float, 3>& c, float a_alpha = 1.0f) { return rgba(c[0], c[1], c[2], a_alpha); };

		// Geometry in on-screen units, around the box's center.
		const int   first = a_dl->VtxBuffer.Size;
		const float cx = (a.x + b.x) * 0.5f;
		const float cy = (a.y + b.y) * 0.5f;
		const float halfW = (b.x - a.x) * 0.5f / kAspect;
		const float hb = (b.y - a.y) * m.bodyHeight;              // the body's height, between its lines' centers
		const float t = (std::max)(1.0f, hb * m.lineWidth);       // light line width
		const float tip = (std::min)(hb * m.tipLength, halfW * 0.45f);  // outer point length
		const float L = cx - halfW + tip;                         // where the straight body starts and ends
		const float R = cx + halfW - tip;
		const float yT = cy - hb * 0.5f;
		const float yB = cy + hb * 0.5f;

		const ImVec2 outline[6] = { ImVec2(L - tip, cy), ImVec2(L, yT), ImVec2(R, yT), ImVec2(R + tip, cy),
			ImVec2(R, yB), ImVec2(L, yB) };
		// The arrow shape at each end: a cropped diamond.
		const float arrowFlat = hb * m.arrowFlatX;
		auto arrow = [&](float a_end, float a_dir, ImVec2 (&a_out)[5]) {
			a_out[0] = ImVec2(a_end - a_dir * hb * m.arrowTipX, cy);
			a_out[1] = ImVec2(a_end - a_dir * hb * m.arrowCornerX, cy - hb * m.arrowCornerY);
			a_out[2] = ImVec2(a_end + a_dir * arrowFlat, cy - hb * m.arrowFlatH);
			a_out[3] = ImVec2(a_end + a_dir * arrowFlat, cy + hb * m.arrowFlatH);
			a_out[4] = ImVec2(a_end - a_dir * hb * m.arrowCornerX, cy + hb * m.arrowCornerY);
		};
		ImVec2      leftArrow[5], rightArrow[5];
		const float shift = hb * m.arrowShiftX;
		arrow(L - shift, 1.0f, leftArrow);
		arrow(R + shift, -1.0f, rightArrow);
		const float ta = t * m.arrowLineWidth;

		auto light = [&](const ImVec2* a_pts, int a_count, float a_width) {
			const auto& lineColor = a_opt.frameLine ? *a_opt.frameLine : m.line;
			a_dl->AddPolyline(a_pts, a_count, opaque(lineColor, m.softAlpha), ImDrawFlags_Closed, a_width * m.softWidth);
			a_dl->AddPolyline(a_pts, a_count, opaque(lineColor, m.lineAlpha), ImDrawFlags_Closed, a_width);
		};

		// The frame, bottom to top, every layer opaque so nothing beneath
		// shows through:
		//   the dark track, inside the straight body;
		a_dl->AddRectFilled(ImVec2(L, yT), ImVec2(R, yB), opaque(m.dark));
		//   dark outer edging around both light lines;
		a_dl->AddPolyline(outline, 6, opaque(m.dark), ImDrawFlags_Closed, t * m.edgeOuter);
		a_dl->AddPolyline(leftArrow, 5, opaque(m.dark), ImDrawFlags_Closed, ta * m.edgeOuter);
		a_dl->AddPolyline(rightArrow, 5, opaque(m.dark), ImDrawFlags_Closed, ta * m.edgeOuter);
		//   the light arrows;
		light(leftArrow, 5, ta);
		light(rightArrow, 5, ta);
		//   a thin dark line around the outline, which only shows where the
		//   outline crosses an arrow (elsewhere it's dark on dark);
		a_dl->AddPolyline(outline, 6, opaque(m.dark), ImDrawFlags_Closed, t * m.edgeInner);
		//   and the light outline on top.
		light(outline, 6, t);

		// Fade the finished frame as one piece (and flash it when empty).
		{
			const float frameOpacity = m.frameOpacity * a_alpha * (frameFlashes ? a_bright : 1.0f);
			// The pass covers just the frame: from its outermost point (the
			// outline's or the arrow's, whichever reaches further) to the other
			// side, and from the top line to the bottom one, plus the edging
			// and a pixel or two of anti-aliasing. Anything else in that box
			// is scaled too, so it's kept as small as the frame allows.
			const float reach = (std::max)(tip, shift + hb * m.arrowTipX);
			const float pad = (std::max)(t * m.edgeOuter, ta * m.edgeOuter) * 0.5f + 2.0f;
			a_dl->AddCallback(ScaleDrawnByOpacity, const_cast<float*>(&frameOpacity), sizeof(float));
			a_dl->AddRectFilled(ImVec2(L - reach - pad, yT - pad), ImVec2(R + reach + pad, yB + pad), IM_COL32_WHITE);
			a_dl->AddCallback(ImDrawCallback_ResetRenderState, nullptr);
		}

		// The colored fill, on top of the frame.
		const float fl = L + hb * m.fillStartX;
		const float fr = R - hb * m.fillStartX;
		const float top = yT + t * m.fillInsetY;
		const float bottom = yB - t * m.fillInsetY;
		if (!a_empty && fr > fl && bottom > top) {
			// Shout meter: two halves receding from the middle. Breath meter:
			// one bar filled from the left, like most meters.
			// The fill is exactly as long as the value says, even while
			// flashing, so it shrinks smoothly all the way to zero. (A shout
			// attempted when nearly ready still shows: the frame flashes too.)
			const float lit = (fr - fl) * (a_opt.fillFrom == 2 ? 0.5f : 1.0f) * a_fraction;
			if (lit > 0.25f) {
				// The color is the bright band; the edges are darker shades of
				// it, never whiter, so it stays saturated. A thin pale line
				// gives the glassy sheen.
				const auto& c = a_color;
				const float al = a_alpha * a_bright;
				const float band = top + (bottom - top) * m.fillBand;
				const ImU32 upper = rgba(c[0] * 0.70f, c[1] * 0.70f, c[2] * 0.75f, al);
				const ImU32 bright = rgba(c[0], c[1], c[2], al);
				const ImU32 lower = rgba(c[0] * 0.40f, c[1] * 0.40f, c[2] * 0.50f, al);
				// The sheen: a pale band, fully opaque along its bottom edge and
				// fading out upwards.
				const ImU32 sheen = rgba(c[0] * 0.5f + 0.5f, c[1] * 0.5f + 0.5f, c[2] * 0.5f + 0.5f, m.sheenAlpha * al);
				const ImU32 sheenClear = rgba(c[0] * 0.5f + 0.5f, c[1] * 0.5f + 0.5f, c[2] * 0.5f + 0.5f, 0.0f);
				const float sheenBottom = top + (bottom - top) * m.sheenY;
				const float sheenTop = (std::max)(top, sheenBottom - (bottom - top) * m.sheenHeight);
				std::vector<std::pair<float, float>> segments;
				if (a_opt.fillFrom == 1) {
					segments.emplace_back(fr - lit, fr);
				} else {
					segments.emplace_back(fl, fl + lit);
					if (a_opt.fillFrom == 2) {
						segments.emplace_back(fr - lit, fr);
					}
				}
				for (const auto& [x0, x1] : segments) {
					a_dl->AddRectFilledMultiColor(ImVec2(x0, top), ImVec2(x1, band), upper, upper, bright, bright);
					a_dl->AddRectFilledMultiColor(ImVec2(x0, band), ImVec2(x1, bottom), bright, bright, lower, lower);
					if (sheenBottom > sheenTop) {
						a_dl->AddRectFilledMultiColor(ImVec2(x0, sheenTop), ImVec2(x1, sheenBottom), sheenClear, sheenClear,
							sheen, sheen);
					}
				}
			}
		}

		// Tick marks: thin lines across the bar at each division, in the
		// frame's light color, over the fill so they show at any level.
		if (a_opt.ticks > 1 && fr > fl) {
			const auto& c = a_opt.frameLine ? *a_opt.frameLine : m.line;
			const ImU32 tick = rgba(c[0], c[1], c[2], 0.85f * a_alpha * (frameFlashes ? a_bright : 1.0f));
			for (int k = 1; k < a_opt.ticks; ++k) {
				const float x = fl + (fr - fl) * static_cast<float>(k) / static_cast<float>(a_opt.ticks);
				a_dl->AddLine(ImVec2(x, yT), ImVec2(x, yB), tick, (std::max)(1.0f, t * 0.6f));
			}
		}

		// Stretch everything just drawn sideways from on-screen units onto the panel.
		for (int i = first; i < a_dl->VtxBuffer.Size; ++i) {
			auto& v = a_dl->VtxBuffer[i];
			v.pos.x = cx + (v.pos.x - cx) * kAspect;
		}
	}

	// Our shout cooldown bar: a dark track with two lit halves that recede
	// from the middle toward the ends as the shout recovers, like vanilla's
	// compass frame, with a soft glow so it reads against bright skies too.
	// a and b are the meter's box corners on the panel. Draws the shout
	// meter (receding from the middle) or the breath meter (from the left).
	// A custom meter's fill color at a given level: the color of the
	// highest stop at or below it (the meter's own color below the first).
	std::array<float, 3> MeterColorAt(const ElementConfig& a_el, float a_level)
	{
		std::array<float, 3> c = a_el.color;
		for (const auto& [from, color] : a_el.colorStops) {
			if (a_level + 1e-4f >= from) {
				c = color;
			}
		}
		return c;
	}

	void DrawShoutMeter(ImDrawList* a_dl, const ShoutMeterState& a_sm, const ElementConfig& a_el, ImVec2 a, ImVec2 b)
	{
		const bool   shout = a_el.path == kShoutMeterPath;
		const bool   custom = IsCustomMeter(a_el.path);
		MeterOptions opt;
		opt.fillFrom = shout ? 2 : custom ? a_el.fillFrom : 0;
		opt.frameFlashes = shout;
		opt.frameLine = (custom && a_el.frameColor) ? &*a_el.frameColor : nullptr;
		opt.ticks = custom ? a_el.ticks : 0;
		const std::array<float, 3> fillColor = custom ? MeterColorAt(a_el, a_sm.fraction) : a_el.color;
		const bool fromLeft = opt.fillFrom != 2;
		const float  alpha = a_sm.alpha * static_cast<float>(a_el.opacity);
		const float  h = b.y - a.y;
		const float  rounding = h * 0.5f;

		auto col = [&](float r, float g, float bl, float al) {
			return IM_COL32(static_cast<int>(r * 255.0f), static_cast<int>(g * 255.0f),
				static_cast<int>(bl * 255.0f), static_cast<int>(std::clamp(al, 0.0f, 1.0f) * 255.0f));
		};

		// Flashing: blink brighter, about four times a second.
		float bright = 1.0f;
		if (a_sm.flashing) {
			bright = 0.5f + 0.5f * std::sin(static_cast<float>(ImGui::GetTime()) * 25.0f);
		}

		if (a_el.style == 0) {
			DrawShoutMeterVanilla(a_dl, a, b, a_sm.fraction, alpha, bright, a_sm.flashing, fillColor, opt, a_sm.empty);
			return;
		}

		// Track (flashing on its own when the meter is empty).
		const bool trackFlashes = a_sm.empty || (a_sm.flashing && opt.frameFlashes);  // as the vanilla style's frame
		a_dl->AddRectFilled(ImVec2(a.x, a.y), ImVec2(b.x, b.y),
			trackFlashes ? col(1.0f, 1.0f, 1.0f, 0.45f * alpha * bright) : col(0.0f, 0.0f, 0.0f, 0.45f * alpha), rounding);
		if (a_sm.empty) {
			return;
		}

		// Lit halves: each covers `fraction` of its side, from the outer end in
		// (or one bar from the left, for the breath meter).
		const float lit = (b.x - a.x) * (fromLeft ? 1.0f : 0.5f) * a_sm.fraction;
		if (lit > 0.5f) {
			const float w = lit;
			const auto& c = fillColor;
			for (const float glow : { 1.0f, 0.0f }) {
				// The first pass is a wider, fainter glow; the second the core.
				const float  grow = glow * h * 0.35f;
				const ImU32  color = glow > 0.0f ? col(c[0], c[1], c[2], 0.35f * alpha * bright) :
				                                    col(c[0], c[1], c[2], alpha * bright);
				if (opt.fillFrom != 1) {
					a_dl->AddRectFilled(ImVec2(a.x - grow, a.y - grow), ImVec2(a.x + w + grow, b.y + grow), color, rounding + grow);
				}
				if (opt.fillFrom != 0) {
					a_dl->AddRectFilled(ImVec2(b.x - w - grow, a.y - grow), ImVec2(b.x + grow, b.y + grow), color, rounding + grow);
				}
			}
		}
	}

	// Rotating by quarter turns. The plane's fractions aren't square on
	// screen (equal fractions look 0.023 / 0.021 times wider than tall, as
	// measured for the crosshair), so points are turned in even on-screen
	// units around the center, then converted back, so a rotated bar keeps
	// its proportions.
	constexpr double kPlaneVisualAspect = 0.023 / 0.021;

	// A point (x, y, in plane fractions) turned a_quarters clockwise around (cx, cy).
	std::pair<double, double> RotatePoint(double a_x, double a_y, double a_cx, double a_cy, int a_quarters)
	{
		double vx = (a_x - a_cx) * kPlaneVisualAspect;
		double vy = a_y - a_cy;
		for (int q = 0; q < (a_quarters & 3); ++q) {
			const double nx = -vy;  // clockwise, with y pointing down
			vy = vx;
			vx = nx;
		}
		return { a_cx + vx / kPlaneVisualAspect, a_cy + vy };
	}

	// A piece's box as it appears once rotated (for outlines).
	Rect RotatedBox(const Rect& a_box, int a_quarters)
	{
		if ((a_quarters & 1) == 0) {
			return a_box;
		}
		const double cx = (a_box.left + a_box.right) * 0.5;
		const double cy = (a_box.top + a_box.bottom) * 0.5;
		const double hw = (a_box.bottom - a_box.top) * 0.5 / kPlaneVisualAspect;
		const double hh = (a_box.right - a_box.left) * 0.5 * kPlaneVisualAspect;
		return { cx - hw, cy - hh, cx + hw, cy + hh };
	}

	void DrawPlane(std::size_t a_plane, const PlaneConfig& a_planeCfg, const std::vector<Piece>& a_pieces,
		ImTextureID a_tex, bool a_editMode, std::size_t a_selected, const std::string& a_selectedName,
		const ShoutMeterState& a_shout, const ShoutMeterState& a_breath, const std::vector<ElementConfig>& a_elements,
		const std::unordered_map<std::string, ShoutMeterState>& a_custom)
	{
		auto* dl = ImGui::GetBackgroundDrawList();
		const double offX = a_planeCfg.offsetX;
		const double offY = a_planeCfg.offsetY;
		const double zoom = a_planeCfg.layoutScale;
		auto         toPanel = [&](double a_x, double a_y) {
            return ToPanel(0.5 + (a_x - 0.5) * zoom + offX, 0.5 + (a_y - 0.5) * zoom + offY);
		};

		for (const auto& p : a_pieces) {
			if (p.plane != a_plane || !p.showing || p.drawn) {
				continue;
			}
			const ImU32 tint = IM_COL32(255, 255, 255, static_cast<int>(p.opacity * 255.0f + 0.5f));
			// Each part keeps its position relative to the whole piece.
			const double sw = p.src.right - p.src.left;
			const double sh = p.src.bottom - p.src.top;
			const double dw = p.dst.right - p.dst.left;
			const double dh = p.dst.bottom - p.dst.top;
			for (const auto& part : p.parts) {
				double l = p.dst.left + (part.left - p.src.left) / sw * dw;
				double t = p.dst.top + (part.top - p.src.top) / sh * dh;
				double r = p.dst.left + (part.right - p.src.left) / sw * dw;
				double b = p.dst.top + (part.bottom - p.src.top) / sh * dh;
				ImVec2 uvMin(static_cast<float>(part.left), static_cast<float>(part.top));
				ImVec2 uvMax(static_cast<float>(part.right), static_cast<float>(part.bottom));
				// Flipping mirrors each part's spot within the piece and runs
				// its texture backwards, so cut-outs stay in the right place.
				if (p.flipX) {
					const double sum = p.dst.left + p.dst.right;
					std::tie(l, r) = std::pair{ sum - r, sum - l };
					std::swap(uvMin.x, uvMax.x);
				}
				if (p.flipY) {
					const double sum = p.dst.top + p.dst.bottom;
					std::tie(t, b) = std::pair{ sum - b, sum - t };
					std::swap(uvMin.y, uvMax.y);
				}
				if (p.rotation == 0) {
					dl->AddImage(a_tex, toPanel(l, t), toPanel(r, b), uvMin, uvMax, tint);
				} else {
					// Turn the part's corners around the piece's center; each
					// keeps its own texture corner.
					const double cx = (p.dst.left + p.dst.right) * 0.5;
					const double cy = (p.dst.top + p.dst.bottom) * 0.5;
					const std::pair<double, double> corners[4] = { { l, t }, { r, t }, { r, b }, { l, b } };
					ImVec2 q[4];
					for (int k = 0; k < 4; ++k) {
						const auto [x, y] = RotatePoint(corners[k].first, corners[k].second, cx, cy, p.rotation);
						q[k] = toPanel(x, y);
					}
					dl->AddImageQuad(a_tex, q[0], q[1], q[2], q[3], ImVec2(uvMin.x, uvMin.y), ImVec2(uvMax.x, uvMin.y),
						ImVec2(uvMax.x, uvMax.y), ImVec2(uvMin.x, uvMax.y), tint);
				}
			}
		}

		// Elements the plugin draws, in their boxes.
		for (const auto& p : a_pieces) {
			if (p.plane != a_plane || !p.showing || !p.drawn || p.index >= a_elements.size()) {
				continue;
			}
			const auto&  el = a_elements[p.index];
			const ImVec2 a = toPanel(p.dst.left, p.dst.top);
			const ImVec2 b = toPanel(p.dst.right, p.dst.bottom);
			// A rotated meter is drawn as usual, then its vertices are turned
			// around its center (in even on-screen units).
			const int  firstVertex = dl->VtxBuffer.Size;
			const auto turn = [&]() {
				if (p.rotation == 0) {
					return;
				}
				const ImVec2 c((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
				// Panel pixels per on-screen unit, sideways, for this plane.
				const float  unit = (b.x - a.x) / static_cast<float>((p.dst.right - p.dst.left) * kPlaneVisualAspect) /
				                   ((b.y - a.y) / static_cast<float>(p.dst.bottom - p.dst.top));
				for (int i = firstVertex; i < dl->VtxBuffer.Size; ++i) {
					auto& v = dl->VtxBuffer[i];
					float vx = (v.pos.x - c.x) / unit;
					float vy = v.pos.y - c.y;
					for (int q = 0; q < p.rotation; ++q) {
						const float nx = -vy;
						vy = vx;
						vx = nx;
					}
					v.pos.x = c.x + vx * unit;
					v.pos.y = c.y + vy;
				}
			};
			if (el.path == kShoutMeterPath) {
				if (a_shout.alpha > 0.0f) {
					DrawShoutMeter(dl, a_shout, el, a, b);
				}
			} else if (el.path == kBreathMeterPath) {
				if (a_breath.alpha > 0.0f) {
					DrawShoutMeter(dl, a_breath, el, a, b);
				}
			} else if (IsCustomMeter(el.path)) {
				if (auto it = a_custom.find(el.path); it != a_custom.end() && it->second.alpha > 0.0f) {
					DrawShoutMeter(dl, it->second, el, a, b);
				}
			} else if (el.path == kCrosshairPath) {
				DrawCrosshair(dl, a, b, el.style, p.opacity);
			}
			turn();
		}

		if (!a_editMode) {
			return;
		}

		constexpr ImU32 kRed = IM_COL32(255, 40, 40, 255);
		constexpr ImU32 kYellow = IM_COL32(255, 220, 0, 230);
		constexpr ImU32 kBlue = IM_COL32(60, 140, 255, 255);

		// The plane itself can't move, only what's drawn on it, so two frames:
		// a thin dim one at the plane's real edge (anything outside it is cut
		// off), and the bright red layout frame, which follows the layout's
		// scale and position. Line the bright one up with the edges of your
		// view.
		constexpr ImU32 kDimRed = IM_COL32(255, 40, 40, 90);
		dl->AddRect(ImVec2(4.0f, 4.0f), ImVec2(kHudSize.x - 4.0f, kHudSize.y - 4.0f), kDimRed, 0.0f, 0, 6.0f);
		dl->AddRect(toPanel(0.0, 0.0), toPanel(1.0, 1.0), kRed, 0.0f, 0, 16.0f);

		// Faint lines through the center of the layout, across and down.
		constexpr ImU32 kFaintRed = IM_COL32(255, 40, 40, 110);
		dl->AddLine(toPanel(0.0, 0.5), toPanel(1.0, 0.5), kFaintRed, 4.0f);
		dl->AddLine(toPanel(0.5, 0.0), toPanel(0.5, 1.0), kFaintRed, 6.0f);

		// Which plane this is and how far away it is.
		{
			const std::string info = std::format("{} plane, {}", a_plane == 0 ? "Main" : "Second",
				a_planeCfg.depthMeters > 0.0f ? std::format("{:.2f} m away", a_planeCfg.depthMeters) :
												"helper's default distance"s);
			const ImVec2 pos = toPanel(0.0, 1.0);
			const ImVec2 at(pos.x + 40.0f, pos.y - 100.0f);
			const ImVec2 size = ImGui::GetFont()->CalcTextSizeA(48.0f, FLT_MAX, 0.0f, info.c_str());
			dl->AddRectFilled(ImVec2(at.x - 8.0f, at.y - 4.0f), ImVec2(at.x + size.x + 8.0f, at.y + size.y + 4.0f),
				IM_COL32(0, 0, 0, 170));
			dl->AddText(ImGui::GetFont(), 48.0f, at, kRed, info.c_str());
		}

		// Every element on this plane in yellow; the selected one in blue.
		const Piece* sel = nullptr;
		bool         selectedHere = false;
		for (const auto& p : a_pieces) {
			if (p.plane != a_plane) {
				continue;
			}
			if (p.index == a_selected) {
				sel = &p;
				continue;
			}
			const Rect box = RotatedBox(p.dst, p.rotation);
			dl->AddRect(toPanel(box.left, box.top), toPanel(box.right, box.bottom), kYellow, 0.0f, 0, 4.0f);
		}

		// Name of the selected element above its box, on its plane (or at
		// the top left of the main plane if it hasn't been seen yet).
		ImVec2 labelPos(60.0f, 40.0f);
		if (sel) {
			const Rect   selBox = RotatedBox(sel->dst, sel->rotation);
			const ImVec2 a = toPanel(selBox.left, selBox.top);
			dl->AddRect(a, toPanel(selBox.right, selBox.bottom), kBlue, 0.0f, 0, 8.0f);
			labelPos = ImVec2(a.x, (std::max)(0.0f, a.y - 64.0f));
			selectedHere = true;
		} else {
			const bool seenElsewhere = std::any_of(a_pieces.begin(), a_pieces.end(),
				[&](const Piece& p) { return p.index == a_selected; });
			selectedHere = a_plane == 0 && !seenElsewhere;
		}
		if (!selectedHere || a_selectedName.empty()) {
			return;
		}
		const std::string label = sel ? a_selectedName : a_selectedName + " (not seen yet)";
		const ImVec2      size = ImGui::GetFont()->CalcTextSizeA(48.0f, FLT_MAX, 0.0f, label.c_str());
		dl->AddRectFilled(ImVec2(labelPos.x - 8.0f, labelPos.y - 4.0f),
			ImVec2(labelPos.x + size.x + 8.0f, labelPos.y + size.y + 4.0f), IM_COL32(0, 0, 0, 170));
		dl->AddText(ImGui::GetFont(), 48.0f, labelPos, kBlue, label.c_str());
	}

	// ---- Settings window (an interactive ImGui VR Helper panel) -------------

	ImGuiVRHelperPluginAPI::Client g_settings;
	ImGuiContext*                  g_settingsCtx = nullptr;
	bool                           g_menuOpen = false;

	// A status message beside the buttons, which disappears five seconds
	// after it was last set (even when the same message is set again). Only
	// set and read inside the settings window's ImGui frame.
	struct StatusText
	{
		std::string text;
		double      at = -100.0;
		StatusText& operator=(std::string a_text)
		{
			text = std::move(a_text);
			at = ImGui::GetTime();
			return *this;
		}
		StatusText& operator=(const char* a_text) { return *this = std::string(a_text ? a_text : ""); }
		bool        empty() const { return text.empty() || ImGui::GetTime() - at > 5.0; }
		const char* c_str() const { return text.c_str(); }
		void        clear() { text.clear(); }
	};
	StatusText g_settingsStatus;

	// The settings save themselves: each change (a slider drag, a run of
	// stick nudges, a click) is one step, kept for Undo and Redo, and saved a
	// moment after it ends. Revert goes back to how they were when the
	// window opened. Per opening of the window.
	struct SettingsHistory
	{
		std::vector<Config> undo, redo;
		Config              stable;            // after the last finished step
		Config              opened;            // when the window opened
		bool                started = false;   // (this opening's)
		bool                stepOpen = false;  // a change in progress
		bool                applied = false;   // an undo, redo, revert or reset just applied: not a new step
		double              lastChange = 0.0;
		double              saveAt = 0.0;      // when to save (0: nothing to save)
	};
	SettingsHistory               g_history;
	constexpr std::size_t         kUndoLimit = 200;

	// a_state's settings, keeping what was found while playing: every element
	// that exists now stays, in today's order (pieces refer to elements by
	// index), and where a widget is in the movie is always today's. An element
	// a_state has gets a_state's settings, including whether it was still
	// untouched (unsaved). One found since a_state was taken stays as it is,
	// or, with a_freshFound (Reset), goes back to how it was first found.
	Config RestoreKeepingDiscovered(const Config& a_state, const Config& a_current, bool a_freshFound = false)
	{
		Config out = a_state;
		out.elements.clear();
		out.elements.reserve(a_current.elements.size());
		for (const auto& now : a_current.elements) {
			const auto it = std::find_if(a_state.elements.begin(), a_state.elements.end(),
				[&](const ElementConfig& e) { return e.path == now.path; });
			if (it != a_state.elements.end()) {
				ElementConfig el = *it;
				el.moviePath = now.moviePath;
				out.elements.push_back(std::move(el));
			} else if (a_freshFound && IsWidgetElement(now.path)) {
				out.elements.push_back(FreshWidgetElement(now.path, now.moviePath));
			} else if (a_freshFound && IsCustomMeter(now.path)) {
				out.elements.push_back(FreshMeterElement(now.path));
			} else {
				out.elements.push_back(now);
			}
		}
		return out;
	}

	struct KnownMesh
	{
		const char* node;
		const char* label;
	};
	constexpr std::array kKnownMeshes{
		KnownMesh{ "UprightHmdNode/skyVR_HMD_info.nif|skyVR_HUD01/@geometry", "Info panel (most of the vanilla HUD)" },
		KnownMesh{ "UprightHmdNode/skyVR_HMD_info.nif|skyVR_HUD01/@node", "Compass" },
		KnownMesh{ "vr_enemyHealthBar.nif", "Floating enemy health bar" },
	};

	// Both hands within about 35 cm of the headset.
	bool HandsNearHead()
	{
		constexpr float kNear = 25.0f;  // game units (70 per meter)
		auto*           player = RE::PlayerCharacter::GetSingleton();
		auto*           vr = player ? player->GetVRNodeData() : nullptr;
		if (!vr || !vr->HmdNode || !vr->LeftWandNode || !vr->RightWandNode) {
			return false;
		}
		const auto& head = vr->HmdNode->world.translate;
		return vr->LeftWandNode->world.translate.GetDistance(head) < kNear &&
		       vr->RightWandNode->world.translate.GetDistance(head) < kNear;
	}

	// Hands near your face and grip pressed four times within 1.5 seconds,
	// with either hand, or only the main hand when another settings-family
	// mod (a helmet visor mod) uses the off hand for the same gesture.
	bool OpenGestureFired()
	{
		using clock = std::chrono::steady_clock;
		static bool              gripWasDown = false;
		static int               presses = 0;
		static clock::time_point firstPress;

		const bool grip = IsVRButtonHeld(5, SettingsGestureHand());  // 5 = grip
		bool       fired = false;
		if (grip && !gripWasDown) {
			if (HandsNearHead()) {
				const auto now = clock::now();
				if (presses == 0 || now - firstPress > std::chrono::milliseconds(1500)) {
					presses = 0;
					firstPress = now;
				}
				if (++presses >= 4) {
					presses = 0;
					fired = true;
				}
			} else {
				presses = 0;
			}
		}
		gripWasDown = grip;
		return fired;
	}

	// Every slider shows and stores three decimal places: dragging or
	// fine-tuning can't produce values with more digits than you can see.
	constexpr float kSliderStep = 0.001f;

	float RoundToStep(float a_value)
	{
		return std::round(a_value / kSliderStep) * kSliderStep;
	}

	// ---- Thumbsticks, read straight from OpenVR ---------------------------
	//
	// The game doesn't see the sticks while the helper's window has focus,
	// and the helper merges both into one scroll, so the settings window reads
	// them itself. Each stick has one job: the off-hand stick nudges the
	// slider the laser is on, the main-hand stick scrolls.
	constexpr float kStickDeadzone = 0.35f;
	bool            g_sticksValid = false;  // read this frame (only while the window shows)
	float           g_offStick[2]{};
	float           g_mainStick[2]{};

	// The runtime's own IVRSystem, straight from openvr_api.dll. Not the
	// game's: SkyrimVRTools wraps that one, and every call to it runs other
	// mods' controller callbacks, which expect the game's main thread; calling
	// it from the render thread crashed Scaleform menus (found in the visor).
	vr::IVRSystem* RuntimeSystem()
	{
		using GetGenericInterfaceFn = void*(__cdecl*)(const char*, std::int32_t*);
		static vr::IVRSystem* system = nullptr;
		static bool           tried = false;
		if (!tried) {
			tried = true;
			if (auto* openvr = GetModuleHandleW(L"openvr_api.dll")) {
				auto         get = reinterpret_cast<GetGenericInterfaceFn>(GetProcAddress(openvr, "VR_GetGenericInterface"));
				std::int32_t error = 0;
				system = get ? static_cast<vr::IVRSystem*>(get(vr::IVRSystem_Version, &error)) : nullptr;
			}
			logger::info("Thumbsticks: {} the runtime's {} directly", system ? "reading from" : "couldn't get", vr::IVRSystem_Version);
		}
		return system;
	}

	bool ReadSticks()
	{
		auto* system = RuntimeSystem();
		if (!system) {
			return false;
		}
		auto read = [&](bool a_right, float (&a_out)[2]) {
			a_out[0] = a_out[1] = 0.0f;
			const auto index = system->GetTrackedDeviceIndexForControllerRole(
				a_right ? vr::TrackedControllerRole_RightHand : vr::TrackedControllerRole_LeftHand);
			if (index == vr::k_unTrackedDeviceIndexInvalid || index >= 64) {
				return;
			}
			// Which of the controller's axes is its stick (found once per device).
			static std::array<int, 64>  axisFor{};
			static std::array<bool, 64> known{};
			if (!known[index]) {
				known[index] = true;
				for (int i = 0; i < 5; ++i) {
					vr::ETrackedPropertyError error{};
					const auto type = system->GetInt32TrackedDeviceProperty(index,
						static_cast<vr::ETrackedDeviceProperty>(vr::Prop_Axis0Type_Int32 + i), &error);
					if (type == vr::k_eControllerAxis_Joystick) {
						axisFor[index] = i;
						break;
					}
				}
			}
			vr::VRControllerState_t state{};
			if (system->GetControllerState(index, &state, sizeof(state))) {
				a_out[0] = state.rAxis[axisFor[index]].x;
				a_out[1] = state.rAxis[axisFor[index]].y;
			}
		};
		const bool offIsRight = g_leftHanded;  // left-handed: the off hand is the right one
		read(offIsRight, g_offStick);
		read(!offIsRight, g_mainStick);
		return true;
	}

	// The off-hand stick's nudge: direction and step size (units), and how
	// often it steps. The stick reads as four 90-degree sectors. Sideways:
	// one unit; up/down: four, up increasing. Past three quarters of a push
	// it steps every 0.1 s, less every 0.4 s.
	bool OffStickNudge(float& a_dir, float& a_units, double& a_interval)
	{
		const float x = g_offStick[0], y = g_offStick[1];
		const float push = std::sqrt(x * x + y * y);
		if (push < kStickDeadzone) {
			return false;
		}
		const bool sideways = std::abs(x) >= std::abs(y);
		a_dir = sideways ? (x > 0.0f ? 1.0f : -1.0f) : (y > 0.0f ? 1.0f : -1.0f);
		a_units = sideways ? 1.0f : 4.0f;
		a_interval = push > 0.75f ? 0.1 : 0.4;
		return true;
	}

	// Whether the window should not scroll this frame: without direct stick
	// reading, the last scroll ticks were mostly sideways (nudging).
	bool g_lastWheelSideways = false;
	bool NudgingNotScrolling()
	{
		if (g_sticksValid) {
			return false;  // we scroll ourselves, from the main-hand stick only
		}
		return g_lastWheelSideways;
	}

	// Fine-tuning with the thumbsticks: while the laser is on a slider, push
	// the off-hand stick left or right to step it by one unit (0.001), or up
	// or down for four. The first push steps at once. Without direct stick
	// reading, the helper's sideways scroll ticks step it by one unit.
	bool FineTune(float& a_value, float a_min, float a_max, float a_unit = kSliderStep)
	{
		static double nextStep = 0.0;
		if (!ImGui::IsItemHovered()) {
			return false;
		}
		const double now = ImGui::GetTime();
		float        dir = 0.0f;
		float        step = a_unit;
		if (g_sticksValid) {
			float  units = 1.0f;
			double interval = 0.1;
			if (!OffStickNudge(dir, units, interval)) {
				nextStep = 0.0;  // released: the next push steps at once
				return false;
			}
			step = a_unit * units;
			if (now < nextStep) {
				return false;
			}
			nextStep = now + interval;
		} else {
			const ImGuiIO& io = ImGui::GetIO();
			if (io.MouseWheelH == 0.0f || std::abs(io.MouseWheelH) <= std::abs(io.MouseWheel)) {
				return false;  // no ticks, or mostly up/down (scrolling)
			}
			dir = io.MouseWheelH > 0.0f ? -1.0f : 1.0f;
		}
		a_value = std::clamp(std::round((a_value + dir * step) / a_unit) * a_unit, a_min, a_max);
		return true;
	}

	// A dropdown with its name on the left (as in most interfaces) and a
	// sensible width. Text after "##" in the name is only an id, not shown.
	bool ComboLeft(const char* a_label, int* a_current, const char* const a_items[], int a_count)
	{
		const std::string_view label(a_label);
		const std::string      text(label.substr(0, label.find("##")));
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(text.c_str());
		ImGui::SameLine();
		// At least the usual width, wider when the chosen option's text needs
		// it: the text, the frame's padding and the arrow button.
		float width = ImGui::GetFontSize() * 14.0f;
		if (a_current && *a_current >= 0 && *a_current < a_count && a_items[*a_current]) {
			const float needed = ImGui::CalcTextSize(a_items[*a_current]).x + ImGui::GetStyle().FramePadding.x * 2.0f +
			                     ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x;
			width = (std::max)(width, needed);
		}
		ImGui::SetNextItemWidth(width);
		const std::string id = std::string("##combo_") + a_label;
		return ImGui::Combo(id.c_str(), a_current, a_items, a_count);
	}

	bool SliderF(const char* a_label, float& a_value, float a_min, float a_max)
	{
		bool changed = ImGui::SliderFloat(a_label, &a_value, a_min, a_max, "%.3f");
		if (changed) {
			a_value = RoundToStep(a_value);
		}
		changed |= FineTune(a_value, a_min, a_max);
		return changed;
	}

	bool SliderDouble(const char* a_label, double& a_value, float a_min, float a_max)
	{
		float v = static_cast<float>(a_value);
		if (SliderF(a_label, v, a_min, a_max)) {
			a_value = v;
			return true;
		}
		return false;
	}

	// A tooltip for the item just drawn, wrapped so long ones don't run off
	// the edge of the panel in VR. The text is printed as it is (not a
	// format string), so a % in it shows as a %.
	void Tip(const char* a_text)
	{
		if (a_text && *a_text && ImGui::BeginItemTooltip()) {
			ImGui::PushTextWrapPos(ImGui::GetFontSize() * 60.0f);
			ImGui::TextUnformatted(a_text);
			ImGui::PopTextWrapPos();
			ImGui::EndTooltip();
		}
	}

	// Whole-number sliders nudge by 1 (up/down: 4).
	bool SliderI(const char* a_label, int& a_value, int a_min, int a_max)
	{
		bool  changed = ImGui::SliderInt(a_label, &a_value, a_min, a_max);
		float v = static_cast<float>(a_value);
		if (FineTune(v, static_cast<float>(a_min), static_cast<float>(a_max), 1.0f)) {
			a_value = static_cast<int>(std::lround(v));
			changed = true;
		}
		return changed;
	}

	// Draws the settings UI, editing a_cfg. Returns true if anything changed.
	bool DrawSettingsUI(Config& a_cfg, const Config& a_base, const std::vector<Piece>& a_pieces)
	{
		bool changed = false;
		const ImGuiIO& io = ImGui::GetIO();
		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
		ImGui::SetNextWindowSize(io.DisplaySize);
		ImGuiWindowFlags flags = ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse;
		if (NudgingNotScrolling()) {
			flags |= ImGuiWindowFlags_NoScrollWithMouse;  // left/right nudges; it doesn't scroll
		}
		ImGui::Begin("HMD HUD settings", nullptr, flags);

		// Changes save themselves. Undo, Redo, Revert and Reset put back an
		// earlier state (keeping elements found while playing) before anything
		// below draws, so the controls show it this same frame.
		auto applyHistory = [&](const Config& a_state, const char* a_message, bool a_freshFound = false) {
			a_cfg = RestoreKeepingDiscovered(a_state, a_cfg, a_freshFound);
			g_history.applied = true;
			changed = true;
			g_settingsStatus = a_message;
		};
		ImGui::BeginDisabled(g_history.undo.empty());
		if (ImGui::Button("Undo")) {
			// (A change still settling counts as done. Its starting point is
			// already on the Undo list, pushed when it began.)
			g_history.stepOpen = false;
			g_history.redo.push_back(a_cfg);
			const Config back = g_history.undo.back();
			g_history.undo.pop_back();
			applyHistory(back, "Undone");
		}
		ImGui::EndDisabled();
		Tip("Goes back one change (each slider drag or click is one). Changes save themselves, so this works even after they're saved.");
		ImGui::SameLine();
		ImGui::BeginDisabled(g_history.redo.empty());
		if (ImGui::Button("Redo")) {
			g_history.undo.push_back(a_cfg);
			const Config forward = g_history.redo.back();
			g_history.redo.pop_back();
			applyHistory(forward, "Redone");
		}
		ImGui::EndDisabled();
		ImGui::SameLine();
		if (ImGui::Button("Revert to when I opened the menu")) {
			g_history.undo.push_back(a_cfg);
			g_history.redo.clear();
			applyHistory(g_history.opened, "Back to how it was when the menu opened");
		}
		Tip("Undoes every change since the menu opened, in one go (Undo brings them back).");
		ImGui::SameLine();
		if (ImGui::Button("Reset everything to defaults")) {
			g_history.undo.push_back(a_cfg);  // (Undo brings your settings back)
			g_history.redo.clear();
			applyHistory(a_base, "Reset everything to the defaults", true);
		}
		Tip("Every setting back to its default, and mod widgets back to how they were found. Undo brings yours back.");
		if (g_history.undo.size() > kUndoLimit) {
			g_history.undo.erase(g_history.undo.begin());
		}
		if (!g_settingsStatus.empty()) {
			ImGui::SameLine();
			ImGui::TextUnformatted(g_settingsStatus.c_str());
		}

		bool edit = g_editMode;
		if (ImGui::Checkbox("Show outlines", &edit)) {
			g_editMode = edit;
		}
		Tip("Draws frames around the planes and every HUD element, with their names and center lines, to help you line things up.");
		ImGui::SameLine();
		if (ImGui::Button("Debug: write troubleshooting info to the log")) {
			g_dumpRequested = true;
			g_meshDumpRequested = true;  // DIAGNOSTIC: the vanilla meshes' panels
			g_settingsStatus = "Troubleshooting info written to SkyrimVR-HMD_HUD.log (in Documents\\My Games\\Skyrim VR\\SKSE)";
		}
		Tip("Writes every HUD element's position, and the HUD meshes found, to SkyrimVR-HMD_HUD.log. Please include the log when reporting a problem.");

		// Other settings-family mods: a button each, which closes this window
		// and opens theirs.
		if (const auto family = FamilyButtons(); !family.empty()) {
			ImGui::TextDisabled("Other settings:");
			for (const auto& m : family) {
				ImGui::SameLine();
				if (ImGui::Button(m.label.c_str())) {
					g_menuOpen = false;
					OpenFamilyMember(m.id);
				}
				Tip("Closes this window and opens that mod's settings.");
			}
		}
		ImGui::TextDisabled("Tip: point at a slider and push the off-hand stick left or right to change it by 0.001 (up or down: 0.004). The main-hand stick scrolls.");
		changed |= ImGui::Checkbox("Hide the HUD in the main menu, loading screens and menus that pause the game",
			&a_cfg.hideInMenus);
		Tip("Hides this HUD wherever the game hides its own: in the main menu, on loading screens, and in menus that pause the game (inventory, map and so on). It stays visible while this window is open.");
		changed |= ImGui::Checkbox("Move mod widgets that overlap vanilla elements to free space (shown where their mod put them)",
			&a_cfg.moveModWidgets);
		Tip("Some mods' widgets sit on top of vanilla elements in the game's HUD, so copying one would also copy part of the other. While the vanilla info panel is hidden, these widgets are moved to empty space in the game's HUD, and still drawn here where their mod put them.");

		// How this window opens (ImGui VR Helper's Shift+F4 menu always works).
		changed |= ImGui::Checkbox("Open this window with four grip taps, both hands near your face", &a_cfg.settingsGesture);
		Tip("Hold both hands near your face and press your main hand's grip four times to open this window.");
		{
			bool              keyOn = a_cfg.menuKey > 0;
			const std::string key = KeyName(keyOn ? a_cfg.menuKey : VK_F10, keyOn ? a_cfg.menuShift : true);
			if (ImGui::Checkbox(("Open this window with " + key + " on the keyboard").c_str(), &keyOn)) {
				a_cfg.menuKey = keyOn ? VK_F10 : 0;
				a_cfg.menuShift = true;
				changed = true;
			}
			Tip("Opens or closes this window from the keyboard. ImGui VR Helper's own menu (Shift+F4) always works too.");
		}

		changed |= SliderF("HUD opacity", a_cfg.opacity, 0.1f, 1.0f);
		Tip("Fades the whole HUD. Each element's own opacity applies on top of this.");

		// Show the whole HUD only while one side of another mod's state applies.
		{
			auto conds = Conditions();
			const auto [curId, curOff] = ParseStateRef(a_cfg.activeWhen);
			if (!a_cfg.activeWhen.empty() &&
				std::none_of(conds.begin(), conds.end(), [&](const Condition& c) { return c.id == curId; })) {
				conds.push_back({ curId, ConditionLabel(curId), true, ConditionOffLabel(curId), {} });
			}
			if (!conds.empty()) {
				std::vector<std::string> labels = { "Always" };
				std::vector<std::string> refs = { "" };
				for (const auto& c : conds) {
					labels.push_back("Only while: " + c.label);
					refs.push_back(StateRef(c.id, false));
					labels.push_back("Only while: " + (c.labelOff.empty() ? "not " + c.label : c.labelOff));
					refs.push_back(StateRef(c.id, true));
				}
				int current = 0;
				for (std::size_t k = 0; k < refs.size(); ++k) {
					if (refs[k] == a_cfg.activeWhen) {
						current = static_cast<int>(k);
					}
				}
				std::vector<const char*> items;
				for (const auto& l : labels) {
					items.push_back(l.c_str());
				}
				if (ComboLeft("Show this HUD", &current, items.data(), static_cast<int>(items.size()))) {
					a_cfg.activeWhen = refs[static_cast<std::size_t>(current)];
					changed = true;
				}
				Tip("Shows the whole HUD all the time, or only while another mod's state applies. While it's hidden, the vanilla HUD shows as normal.");
			}
		}

		// ---- Planes
		const bool planesOpen = ImGui::CollapsingHeader("Planes");  // closed by default: rarely changed
		Tip("Where the HUD's two planes sit in your view: their distance, size and position.");
		if (planesOpen) {
			ImGui::TextWrapped("Distance changes how far away a plane feels, not how big it looks. "
							   "Size is how much of your view it covers. 0 uses ImGui VR Helper's setting. "
							   "ImGui VR Helper always centers a plane on your headset's view, so to center the HUD "
							   "for your eyes: make the plane bigger than your view (Size above 1), shrink the layout "
							   "back down (Layout scale, about 1 / Size), then move the layout. The bright red frame "
							   "is your layout; the dim one is the plane's real edge.");
			const char* names[kPlaneCount] = { "Main plane", "Second plane" };
			for (std::size_t i = 0; i < kPlaneCount; ++i) {
				auto& pl = a_cfg.planes[i];
				ImGui::PushID(static_cast<int>(i));
				ImGui::SeparatorText(names[i]);
				// While another mod has taken over this plane, its sliders are
				// replaced by a note saying so.
				const auto ov = PlaneOverrideOf(i);
				const auto controlledBy = [&](const char* a_what) {
					// The owner is a state; name the mod that registered it.
					const std::string ownerPlugin = ConditionOwner(ov.owner);
					ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f),
						"%s is currently controlling this plane's %s (while: %s). It has to release it before it can be changed here.",
						FriendlyPluginName(ownerPlugin.empty() ? ov.owner : ownerPlugin).c_str(), a_what,
						ConditionLabel(ov.owner).c_str());
				};
				if (ov.depth > 0.0f) {
					controlledBy("distance");
				} else {
					if (SliderF("Distance (m)", pl.depthMeters, 0.0f, 5.0f)) {
						changed = true;
						g_panelDirty = true;
					}
					Tip("How far away the plane feels (0.2 to 5 m). It doesn't change how big things look. 0 uses ImGui VR Helper's setting.");
				}
				if (ov.coverage > 0.0f) {
					controlledBy("size");
				} else {
					if (SliderF("Size", pl.coverage, 0.0f, 1.6f)) {
						changed = true;
						g_panelDirty = true;
					}
					Tip("How much of your view the plane covers. Above 1 it's bigger than your view, which leaves room to move the layout. 0 uses ImGui VR Helper's setting.");
				}
				changed |= SliderF("Layout scale", pl.layoutScale, 0.25f, 1.5f);
				Tip("Shrinks or grows everything on this plane. With the plane bigger than your view, about 1 / Size keeps things their usual size.");
				changed |= SliderF("Move across", pl.offsetX, -0.5f, 0.5f);
				Tip("Moves everything on this plane right (+) or left (-).");
				changed |= SliderF("Move down", pl.offsetY, -0.5f, 0.5f);
				Tip("Moves everything on this plane down (+) or up (-).");
				ImGui::PopID();
			}
		}

		// ---- Vanilla meshes
		const bool meshesOpen = ImGui::CollapsingHeader("Vanilla HUD meshes");
		Tip("The game's own VR HUD panels: hide them, or leave them as they are.");
		if (meshesOpen) {
			ImGui::TextWrapped("Hide parts of the game's own VR HUD, or leave them as the game (or VRIK) has them.");
			if (ImGui::Checkbox("Give renamed HUD meshes their vanilla names back (lets VRIK find the compass)",
					&a_cfg.restoreVanillaNodeNames)) {
				changed = true;
			}
			Tip("Some HUD mods (VR HUD UI Reworked, for one) rename the vanilla HUD meshes, which stops VRIK from finding the compass. This gives them their vanilla names back while the game runs. No files are changed.");
			auto findMesh = [&](const std::string& node) -> VanillaMesh* {
				for (auto& m : a_cfg.vanillaMeshes) {
					if (m.node == node) {
						return &m;
					}
				}
				return nullptr;
			};
			// Each mesh: leave it, hide it, or (once another mod has added a
			// condition) hide it only while that condition is on.
			const auto conds = Conditions();
			auto meshChoice = [&](const char* a_label, const std::string& a_node, VanillaMesh* a_mesh) {
				std::vector<std::string> labels = { "Leave as the game has it", "Hide" };
				std::vector<std::string> refs = { "", "" };
				const bool isInfoPanel = a_node == "UprightHmdNode/skyVR_HMD_info.nif|skyVR_HUD01/@geometry";
				if (isInfoPanel) {
					labels.push_back("Hide all but its subtitles");
					refs.push_back(kKeepSubtitles);
				}
				for (const auto& c : conds) {
					labels.push_back("Hide only while: " + c.label);
					refs.push_back(StateRef(c.id, false));
					labels.push_back("Hide only while: " + (c.labelOff.empty() ? "not " + c.label : c.labelOff));
					refs.push_back(StateRef(c.id, true));
				}
				int current = 0;
				if (a_mesh) {
					if (!a_mesh->hideWhile.empty()) {
						current = 1;
						for (std::size_t k = 2; k < refs.size(); ++k) {  // states, or keeping the subtitles
							if (refs[k] == a_mesh->hideWhile) {
								current = static_cast<int>(k);
							}
						}
					} else {
						current = a_mesh->hide ? 1 : 0;
					}
				}
				std::vector<const char*> items;
				for (const auto& l : labels) {
					items.push_back(l.c_str());
				}
				if (ComboLeft(a_label, &current, items.data(), static_cast<int>(items.size()))) {
					VanillaMesh m{ a_node, current == 1, current >= 2 ? refs[static_cast<std::size_t>(current)] : "" };
					if (a_mesh) {
						*a_mesh = m;
					} else {
						a_cfg.vanillaMeshes.push_back(m);
					}
					changed = true;
				}
				Tip(isInfoPanel ? "Hide: hidden while this HUD is running. Leave as the game has it: shown as normal. "
				                  "Hide all but its subtitles: keeps the vanilla subtitles, which you can then resize and move."
				                : "Hide: hidden while this HUD is running. Leave as the game has it: shown as normal, "
				                  "so VRIK can still show and hide the compass, for example.");
			};
			for (const auto& km : kKnownMeshes) {
				meshChoice(km.label, km.node, findMesh(km.node));
				// With only its subtitles kept: their size and height.
				if (const auto* m = findMesh(km.node); m && m->hideWhile == kKeepSubtitles) {
					ImGui::Indent();
					changed |= SliderF("Subtitles' size", a_cfg.keptSubtitleScale, 0.0f, 2.0f);
					Tip("Resizes the vanilla subtitles around their center (1 = vanilla size).");
					changed |= SliderF("Subtitles' height (+ up, - down, in panel heights)", a_cfg.keptSubtitleOffset, -5.0f, 5.0f);
					Tip("Moves the vanilla subtitles up (+) or down (-).");
					ImGui::Unindent();
				}
			}
			for (std::size_t i = 0; i < a_cfg.vanillaMeshes.size(); ++i) {
				const std::string node = a_cfg.vanillaMeshes[i].node;
				const bool        known = std::any_of(kKnownMeshes.begin(), kKnownMeshes.end(),
                    [&](const KnownMesh& km) { return node == km.node; });
				if (!known) {
					meshChoice(node.c_str(), node, &a_cfg.vanillaMeshes[i]);
				}
			}
		}

		// ---- Elements
		if (ImGui::CollapsingHeader("HUD elements", ImGuiTreeNodeFlags_DefaultOpen) && !a_cfg.elements.empty()) {
			const std::size_t n = a_cfg.elements.size();
			std::size_t       sel = g_selected % n;

			// Vanilla elements first (with our shout meter and crosshair, which
			// stand in for vanilla ones), then anything other mods added.
			auto isModElement = [](const ElementConfig& e) { return IsModElement(e.path); };
			ImGui::BeginChild("##list", ImVec2(io.DisplaySize.x * 0.32f, 0.0f), ImGuiChildFlags_Borders);
			// The order to list them in: vanilla ones as they are, then the
			// mod section with the breath meter first.
			std::vector<std::size_t> order;
			for (std::size_t i = 0; i < n; ++i) {
				if (!isModElement(a_cfg.elements[i])) {
					order.push_back(i);
				}
			}
			for (std::size_t i = 0; i < n; ++i) {
				if (a_cfg.elements[i].path == kBreathMeterPath) {
					order.push_back(i);
				}
			}
			for (std::size_t i = 0; i < n; ++i) {
				if (isModElement(a_cfg.elements[i]) && a_cfg.elements[i].path != kBreathMeterPath) {
					order.push_back(i);
				}
			}
			for (const bool modSection : { false, true }) {
				bool any = false;
				for (const std::size_t i : order) {
					const auto& el = a_cfg.elements[i];
					if (isModElement(el) != modSection) {
						continue;
					}
					if (modSection && !any) {
						ImGui::SeparatorText("Added by mods");
					}
					any = true;
					std::string label = DisplayName(el.path, el.label);
					const bool  missing = IsWidgetElement(el.path) && el.moviePath.empty();
					if (missing) {
						label += "  (not installed)";
					} else if (el.show.hidden) {
						label += "  (hidden)";
					}
					ImGui::PushID(static_cast<int>(i));
					if (missing) {
						ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
					}
					if (ImGui::Selectable(label.c_str(), i == sel)) {
						sel = i;
						g_selected = i;
					}
					if (missing) {
						ImGui::PopStyleColor();
					}
					ImGui::PopID();
				}
			}
			ImGui::EndChild();
			ImGui::SameLine();

			ImGui::BeginChild("##details", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders);
			auto&      el = a_cfg.elements[sel];
			const bool changedBefore = changed;
			const std::string name = DisplayName(el.path, el.label);
			ImGui::TextUnformatted(name.c_str());
			if (name != el.path) {
				ImGui::TextDisabled("%s", el.path.c_str());  // the real name, for config files
			}
			ImGui::Separator();

			// When it shows: hidden, or while any of the ticked situations
			// applies (none ticked = always).
			{
				ImGui::SeparatorText("Show");
				auto& s = el.show;
				bool  showChanged = false;
				bool  shown = !s.hidden;
				if (ImGui::Checkbox("Show this element", &shown)) {
					s.hidden = !shown;
					showChanged = true;
				}
				Tip("Untick to hide this element. While it's shown, tick situations below to show it only then.");
				if (!s.hidden) {
					ImGui::TextDisabled(s.Always() ? "Shown all the time. Tick any of these to show it only then:"
					                               : "Shown while any of the ticked ones applies:");
					auto flag = [&](const char* a_label, std::uint32_t a_flag, const char* a_tip) {
						bool on = (s.when & a_flag) != 0;
						if (ImGui::Checkbox(a_label, &on)) {
							s.when = on ? (s.when | a_flag) : (s.when & ~a_flag);
							showChanged = true;
						}
						Tip(a_tip);
						return on;
					};

					// Two columns, opposites side by side: one row per pair.
					auto conds = Conditions();
					for (const auto& [id, invert] : s.conditions) {
						if (std::none_of(conds.begin(), conds.end(), [&](const Condition& c) { return c.id == id; })) {
							conds.push_back({ id, ConditionLabel(id), true, ConditionOffLabel(id), {} });
						}
					}
					if (ImGui::BeginTable("##show", 2, ImGuiTableFlags_SizingStretchSame)) {
						ImGui::TableNextRow();
						ImGui::TableNextColumn();
						flag("In combat", kShowInCombat, nullptr);
						ImGui::TableNextColumn();
						flag("Out of combat", kShowOutOfCombat, nullptr);
						ImGui::TableNextRow();
						ImGui::TableNextColumn();
						flag("Weapons drawn", kShowWeaponDrawn, nullptr);
						ImGui::TableNextColumn();
						flag("Weapons sheathed", kShowWeaponSheathed, nullptr);
						ImGui::TableNextRow();
						ImGui::TableNextColumn();
						flag("A button is held", kShowButtonHeld, "While you hold a controller button (choose which below). Handy for a crosshair you only want while aiming.");
						ImGui::TableNextColumn();
						flag("A palm faces up", kShowPalmUp, "While you hold a hand palm up, like VRIK's compass gesture (choose which hand below).");
						// Other mods' states (plus any this element uses whose mod
						// isn't installed this session): on and off side by side.
						for (const auto& c : conds) {
							ImGui::TableNextRow();
							for (const bool invert : { false, true }) {
								ImGui::TableNextColumn();
								auto it = std::find(s.conditions.begin(), s.conditions.end(), std::make_pair(c.id, invert));
								bool on = it != s.conditions.end();
								const std::string label =
									"While: " + (invert ? (c.labelOff.empty() ? "not " + c.label : c.labelOff) : c.label) +
									"##" + c.id + (invert ? "_off" : "_on");
								if (ImGui::Checkbox(label.c_str(), &on)) {
									if (on) {
										s.conditions.emplace_back(c.id, invert);
									} else if (it != s.conditions.end()) {
										s.conditions.erase(it);
									}
									showChanged = true;
								}
							}
						}
						ImGui::EndTable();
					}

					// The settings that go with a ticked button or palm, full width.
					if (s.when & kShowButtonHeld) {
						int current = 0;
						for (int k = 0; k < static_cast<int>(kButtons.size()); ++k) {
							if (kButtons[k].id == el.button) {
								current = k;
							}
						}
						std::array<const char*, kButtons.size()> labels{};
						for (std::size_t k = 0; k < kButtons.size(); ++k) {
							labels[k] = kButtons[k].label;
						}
						if (ComboLeft("Button", &current, labels.data(), static_cast<int>(labels.size()))) {
							el.button = kButtons[current].id;
							changed = true;
						}
						Tip("The controller button to hold to show this element.");
						const char* hands[] = { "Either hand", "Off hand", "Main hand" };
						changed |= ComboLeft("Button's hand", &el.hand, hands, 3);
						Tip("Which hand's button counts. Main and off hand swap in the game's left-handed mode.");
					}
					if (s.when & kShowPalmUp) {
						const char* hands[] = { "Either hand", "Off hand", "Main hand" };
						changed |= ComboLeft("Palm's hand", &el.palmHand, hands, 3);
						Tip("Which hand's palm counts. Main and off hand swap in the game's left-handed mode.");
					}
				}
				if (showChanged) {
					const bool hadAny = !s.Always();
					s.Normalize();
					if (hadAny && s.Always()) {
						g_settingsStatus = "Those together cover every case, so the element now always shows.";
					}
					changed = true;
				}
			}

			const char* planes[] = { "Main", "Second" };
			int         plane = static_cast<int>(el.plane);
			if (ComboLeft("Plane", &plane, planes, 2)) {
				el.plane = static_cast<std::size_t>(plane);
				changed = true;
			}
			Tip("Which plane this element is drawn on. The second plane can sit at another distance: a crosshair at the distance you aim at, say.");

			ImGui::SeparatorText("Position");
			const bool drawn = IsDrawnElement(el.path);
			if (drawn) {
				if (!el.x) {
					el.x = 0.5;
					el.y = 0.5;
				}
				changed |= SliderDouble("Across", *el.x, 0.0f, 1.0f);
				Tip("Where its center goes: 0 is the plane's left edge, 1 its right edge.");
				changed |= SliderDouble("Down", *el.y, 0.0f, 1.0f);
				Tip("Where its center goes: 0 is the plane's top edge, 1 its bottom edge.");
			}
			int mode = drawn ? -1 : el.x ? 2 : (el.dx || el.dy) ? 1 : 0;
			const int oldMode = mode;
			if (!drawn) {
				ImGui::RadioButton("Where vanilla puts it", &mode, 0);
				ImGui::RadioButton("Moved from where vanilla puts it (recommended)", &mode, 1);
				Tip("Offset from the element's location on the vanilla HUD plane, so it stays put even when it changes size.");
				ImGui::RadioButton("Centered at a point (only for things that never change size)", &mode, 2);
				Tip("Its center is placed at a point on the plane. Elements that change size (text, a draining enchantment meter) drift as their center does.");
			}
			if (mode != oldMode) {
				// Convert so the element stays where it is on screen, using
				// where it was last drawn.
				const Piece* cur = nullptr;
				for (const auto& p : a_pieces) {
					if (p.index == sel) {
						cur = &p;
					}
				}
				const bool   haveCur = cur && cur->hasAnchor;
				const double cx = haveCur ? (cur->dst.left + cur->dst.right) * 0.5 : 0.5;
				const double cy = haveCur ? (cur->dst.top + cur->dst.bottom) * 0.5 : 0.5;
				el.x.reset();
				el.y.reset();
				el.dx.reset();
				el.dy.reset();
				if (mode == 1) {
					if (haveCur) {
						// Center = anchor + offset + (vanilla center - anchor) * scale.
						const double vcx = (cur->src.left + cur->src.right) * 0.5;
						const double vcy = (cur->src.top + cur->src.bottom) * 0.5;
						el.dx = cx - cur->ax - (vcx - cur->ax) * el.width;
						el.dy = cy - cur->ay - (vcy - cur->ay) * el.height;
					} else {
						el.dx = 0.0;
						el.dy = 0.0;
					}
				} else if (mode == 2) {
					el.x = cx;
					el.y = cy;
				}
				changed = true;
			}
			if (mode == 1) {
				if (!el.dx) {
					el.dx = 0.0;
				}
				if (!el.dy) {
					el.dy = 0.0;
				}
				changed |= SliderDouble("Move across", *el.dx, -1.0f, 1.0f);
				Tip("Right (+) or left (-) from where the game puts it.");
				changed |= SliderDouble("Move down", *el.dy, -1.0f, 1.0f);
				Tip("Down (+) or up (-) from where the game puts it.");
			} else if (mode == 2) {
				changed |= SliderDouble("Across", *el.x, 0.0f, 1.0f);
				Tip("Where its center goes: 0 is the plane's left edge, 1 its right edge.");
				changed |= SliderDouble("Down", *el.y, 0.0f, 1.0f);
				Tip("Where its center goes: 0 is the plane's top edge, 1 its bottom edge.");
			}

			ImGui::SeparatorText("Look");
			// Size: one Scale slider by default; width and height separately
			// when the box is ticked. The box isn't saved: it starts ticked
			// when an element's width and height differ, and is remembered
			// for the rest of the session.
			{
				static std::unordered_map<std::string, bool> separate;
				auto [it, inserted] = separate.try_emplace(el.path, std::abs(el.width - el.height) > 1e-6);
				const float maxSize = drawn ? 1.0f : 3.0f;
				const float minSize = drawn ? 0.001f : 0.1f;
				ImGui::Checkbox("Adjust height and width separately", &it->second);
				Tip("Untick for one slider that keeps the element's proportions.");
				if (it->second) {
					changed |= SliderDouble(drawn ? "Width (of the plane)" : "Width", el.width, minSize, maxSize);
					Tip(drawn ? nullptr : "1 is the vanilla width.");
					changed |= SliderDouble(drawn ? "Height (of the plane)" : "Height", el.height, minSize, maxSize);
					Tip(drawn ? nullptr : "1 is the vanilla height.");
				} else {
					// Scale follows the width; the height keeps its proportion
					// to it (the same value, unless they were set differently).
					const double oldW = el.width;
					if (SliderDouble(drawn ? "Size (of the plane)" : "Scale", el.width, minSize, maxSize)) {
						if (oldW > 0.0) {
							el.height = el.height * el.width / oldW;
						}
						changed = true;
					}
					Tip(drawn ? "Its height and width."
					          : "1 is the vanilla size. It grows or shrinks around the element's fixed point.");
				}
			}
			changed |= SliderDouble("Opacity", el.opacity, 0.0f, 1.0f);
			Tip("0 is invisible, 1 fully opaque.");

			if (IsMeterElement(el.path)) {
				const char* styles[] = { "Vanilla-style frame", "Simple glowing bar" };
				changed |= ComboLeft("Style", &el.style, styles, 2);
				Tip("Vanilla-style frame matches the game's own bars. The simple glowing bar has no frame.");
				changed |= ImGui::ColorEdit3("Color", el.color.data());
				Tip("The bar's fill color.");
				if (IsCustomMeter(el.path)) {
					// Custom meters: fill direction, frame color, tick marks,
					// and fill colors that change with the level.
					const char* fills[] = { "From the left", "From the right", "From the middle out" };
					changed |= ComboLeft("Fills", &el.fillFrom, fills, 3);
					Tip("Which way the bar fills as its value rises.");
					bool customFrame = el.frameColor.has_value();
					if (ImGui::Checkbox("Own frame color", &customFrame)) {
						el.frameColor = customFrame ? std::optional(std::array<float, 3>{ 0.388f, 0.388f, 0.388f }) : std::nullopt;
						changed = true;
					}
					Tip("Tints the frame's light lines with a color of your choice, instead of vanilla gray.");
					if (el.frameColor) {
						ImGui::SameLine();
						changed |= ImGui::ColorEdit3("##frame", el.frameColor->data(), ImGuiColorEditFlags_NoInputs);
					}
					changed |= SliderI("Divisions marked (0 = none)", el.ticks, 0, 10);
					Tip("Splits the bar into this many equal parts, with a line between each: 4 draws 3 lines, marking the quarters.");
					ImGui::TextDisabled("Fill color from each level up (below the first: the color above):");
					for (std::size_t k = 0; k < el.colorStops.size(); ++k) {
						ImGui::PushID(static_cast<int>(k));
						auto& [from, c] = el.colorStops[k];
						changed |= ImGui::ColorEdit3("##stop", c.data(), ImGuiColorEditFlags_NoInputs);
						ImGui::SameLine();
						changed |= SliderF("From level", from, 0.0f, 1.0f);
						Tip("The fill takes this color from this level up (0 empty, 1 full), until the next color level.");
						ImGui::SameLine();
						if (ImGui::SmallButton("Remove")) {
							el.colorStops.erase(el.colorStops.begin() + static_cast<std::ptrdiff_t>(k));
							changed = true;
							ImGui::PopID();
							break;
						}
						ImGui::PopID();
					}
					if (ImGui::SmallButton("Add a color level")) {
						el.colorStops.emplace_back(0.5f, el.color);
						changed = true;
					}
					Tip("Adds a fill color that takes over from a level of your choice: red below a quarter, say, by making the main color red and adding another from 0.25.");
					std::sort(el.colorStops.begin(), el.colorStops.end(),
						[](const auto& a, const auto& b) { return a.first < b.first; });
					if (!el.sourceType.empty()) {
						ImGui::TextDisabled("Shows %s %s, from %.2f (empty) to %.2f (full).",
							el.sourceType == "global" ? "the global variable" : el.sourceType == "questStage" ? "the stage of quest" : "the actor value",
							el.sourceForm.c_str(), el.sourceMin, el.sourceMax);
					} else {
						ImGui::TextDisabled("Its value is set by the mod that added it.");
					}
				} else {
					changed |= SliderF("Fade-in time (s)", el.fadeInSeconds, 0.0f, 5.0f);
					Tip("How long the meter takes to fade in when it appears.");
				}
				if (el.path == kShoutMeterPath) {
					ImGui::TextDisabled("Meant as an alternative to Compass (with shout meter): show one or the other.");
				} else if (el.path == kBreathMeterPath) {
					ImGui::TextDisabled("Shown while underwater; flashes when nearly out of breath.");
				}
			} else if (el.path == kCrosshairPath) {
				const char* styles[] = { "Vanilla-style star", "Circle" };
				changed |= ComboLeft("Style", &el.style, styles, 2);
				Tip("Put the crosshair on the second plane at the distance you aim at, and move it until it lines up with where your shouts go.");
			}

			if (!drawn) {
				changed |= ImGui::Checkbox("Flip left-right", &el.flipX);
				Tip("Mirrors the element left to right.");
				ImGui::SameLine();
				changed |= ImGui::Checkbox("Flip upside down", &el.flipY);
				Tip("Mirrors the element top to bottom.");
			}
			if (StatMeterFor(el.path)) {
				changed |= ImGui::Checkbox("Faster fade out when full (after 1 s, over 1 s)", &el.fadeWhenFull);
				Tip("The game keeps a full bar on screen for a while. This fades it out 1 second after it fills, over 1 second, and brings it back as soon as the stat drops below full.");
			}
			if (el.path != kCrosshairPath) {
				const char* turns[] = { "Not rotated", "90 degrees clockwise", "180 degrees", "90 degrees counterclockwise" };
				changed |= ComboLeft("Rotation", &el.rotation, turns, 4);
				Tip("Turns the element around its center, after any flipping. Useful for vertical bars.");
			}

			const bool trimOpen = !drawn && ImGui::TreeNode("Trim the element's box");
			if (!drawn) {
				Tip("Trims the edges of the element's box, for elements whose box is bigger than what they show.");
			}
			if (trimOpen) {
				changed |= SliderDouble("Left", el.crop[0], 0.0f, 0.2f);
				changed |= SliderDouble("Top", el.crop[1], 0.0f, 0.2f);
				changed |= SliderDouble("Right", el.crop[2], 0.0f, 0.2f);
				changed |= SliderDouble("Bottom", el.crop[3], 0.0f, 0.2f);
				ImGui::TreePop();
			}
			if (!el.measure.empty()) {
				ImGui::TextDisabled("Sized by: %s", DisplayName(el.measure).c_str());
			}
			if (IsWidgetElement(el.path)) {
				if (el.moviePath.empty()) {
					ImGui::TextDisabled("This mod's widget isn't in the HUD right now (not installed, or not added yet).");
				} else {
					ImGui::TextDisabled("Widget from %s.swf, currently at %s", el.path.substr(7).c_str(), el.moviePath.c_str());
				}
			}
			if (el.detected) {
				ImGui::TextDisabled("Found automatically. It's saved once you change something.");
			}
			if (changed && !changedBefore) {
				el.detected = false;  // changed, so it's saved from now on
			}
			ImGui::EndChild();
		}

		ImGui::End();
		return changed;
	}

	// Runs the settings panel each frame: opening (key or gesture), focus,
	// controller input, drawing, and the blit into the helper's panel. Uses
	// the same CmdLists fix as the HUD.
	void RenderSettings(ID3D11Device* a_device, ID3D11DeviceContext* a_ctx, int a_menuKey, bool a_menuShift, bool a_gesture)
	{
		if (!g_settings.IsConnected()) {
			return;
		}
		auto* api = ImGuiVRHelperPluginAPI::GetImGuiVRHelperInterface001();
		if (!api) {
			return;
		}

		ImGuiContext* prev = ImGui::GetCurrentContext();
		if (!g_settingsCtx) {
			g_settingsCtx = ImGui::CreateContext();
			ImGui::SetCurrentContext(g_settingsCtx);
			ImGuiIO& io = ImGui::GetIO();
			io.IniFilename = nullptr;
			io.LogFilename = nullptr;
			ImGui::StyleColorsDark();
			if (!ImGui_ImplDX11_Init(a_device, a_ctx)) {
				logger::error("Settings: ImGui DX11 backend init failed");
				ImGui::DestroyContext(g_settingsCtx);
				g_settingsCtx = nullptr;
				ImGui::SetCurrentContext(prev);
				return;
			}
		}
		ImGui::SetCurrentContext(g_settingsCtx);

		static bool keyWasDown = false;
		// The gesture is always tracked (so presses don't build up while it's
		// off), but only opens the window when it's enabled.
		const bool gestureFired = OpenGestureFired();
		if (KeyPressed(a_menuKey, keyWasDown, a_menuShift) || (a_gesture && gestureFired)) {
			g_menuOpen = !g_menuOpen;
		}
		if (g_openRequested.exchange(false)) {
			g_menuOpen = true;  // another settings-family mod sent us here
		}
		g_settings.ReconcileFocus(g_menuOpen);
		const bool shown = g_menuOpen;

		// Outlines on while the settings are open; back to before when closed.
		static bool lastShown = false;
		static bool editBefore = false;
		if (shown != lastShown) {
			if (shown) {
				editBefore = g_editMode;
				g_editMode = true;
				g_settingsStatus.clear();
			} else {
				g_editMode = editBefore;
			}
			lastShown = shown;
		}

		const bool hasPanel = g_settings.ApplyPanelDisplaySize();
		ImGuiIO&   io = ImGui::GetIO();
		if (!hasPanel || io.DisplaySize.x <= 0.0f || io.DisplaySize.y <= 0.0f) {
			io.DisplaySize = ImVec2(1920.0f, 1080.0f);  // until the helper has made our panel
		}

		// Readable text: scale everything to the panel's size, once.
		static bool scaled = false;
		if (!scaled && hasPanel) {
			const float s = (std::max)(1.0f, io.DisplaySize.y / 900.0f);
			ImGui::GetStyle().ScaleAllSizes(s);
			ImGui::GetStyle().FontScaleMain = s;
			scaled = true;
			logger::info("Settings: panel {}x{}, UI scale {:.2f}", io.DisplaySize.x, io.DisplaySize.y, s);
		}

		g_settings.PumpKeyboard();
		// Only while the window shows: nothing else needs the sticks.
		g_sticksValid = shown && ReadSticks();
		// With the sticks read directly, the helper's own stick scrolling is
		// off (a deadzone it can't reach) and the main-hand stick scrolls
		// instead, smoothly, a tenth as fast in an open dropdown.
		g_settings.PumpInput(shown, g_sticksValid ? 2.0f : 0.15f);
		if (shown && g_sticksValid && std::abs(g_mainStick[1]) > 0.15f) {
			const bool  dropdown = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
			const float perFrame = dropdown ? 0.0333f : 0.333f;  // the helper's rate: ~1 tick per 3 frames at full push
			ImGui::GetIO().AddMouseWheelEvent(0.0f, g_mainStick[1] * perFrame);
		}

		ImGui_ImplDX11_NewFrame();
		ImGui::NewFrame();
		{
			const ImGuiIO& frameIo = ImGui::GetIO();
			if (frameIo.MouseWheel != 0.0f || frameIo.MouseWheelH != 0.0f) {
				g_lastWheelSideways = std::abs(frameIo.MouseWheelH) > std::abs(frameIo.MouseWheel);
			}
		}
		if (g_saveFailed.exchange(false)) {
			g_settingsStatus = "Saving failed; see the log";
		}
		if (shown) {
			auto&  h = g_history;
			Config cfg, base;
			{
				std::scoped_lock lk{ g_configMutex };
				cfg = g_config;
				base = g_baseConfig;
			}
			if (!h.started) {  // (the window just opened: its starting point)
				h.started = true;
				h.stable = h.opened = cfg;
				h.undo.clear();
				h.redo.clear();
				h.stepOpen = false;
				h.applied = false;
			}
			std::vector<Piece> pieces;
			{
				std::scoped_lock lk{ g_piecesMutex };
				pieces = g_pieces;
			}
			if (DrawSettingsUI(cfg, base, pieces)) {
				{
					std::scoped_lock lk{ g_configMutex };
					g_config = cfg;
					PublishConfigLocked();
				}
				g_layoutChanged = true;
				if (h.applied) {  // (an undo, redo, revert or reset: saved, not a new step)
					h.applied = false;
					h.stable = cfg;
					h.stepOpen = false;
					h.saveAt = ImGui::GetTime() + 0.3;  // (a burst of presses writes once)
				} else {
					if (!h.stepOpen) {  // a new step begins: what it started from, kept for Undo
						h.undo.push_back(h.stable);
						if (h.undo.size() > kUndoLimit) {
							h.undo.erase(h.undo.begin());
						}
						h.redo.clear();
						h.stepOpen = true;
					}
					h.lastChange = ImGui::GetTime();
				}
			}
			// A step ends once nothing's being dragged, the off-hand stick is
			// let go (a light push nudges only every 0.4 s, so one hold would
			// otherwise split into several steps) and nothing changed for a
			// moment; it's saved then.
			const bool nudging = g_sticksValid && std::hypot(g_offStick[0], g_offStick[1]) >= kStickDeadzone;
			if (h.stepOpen && !ImGui::IsAnyItemActive() && !nudging && ImGui::GetTime() - h.lastChange > 0.4) {
				h.stepOpen = false;
				h.stable = cfg;
				h.saveAt = ImGui::GetTime();
			}
		} else if (g_history.started) {
			// The window closed: anything settling is saved now, and the next
			// opening starts afresh.
			if (g_history.stepOpen) {
				g_history.stepOpen = false;
				g_history.saveAt = ImGui::GetTime();
			}
			g_history.started = false;
			g_history.undo.clear();
			g_history.redo.clear();
		}
		if (g_history.saveAt > 0.0 && ImGui::GetTime() >= g_history.saveAt) {
			g_history.saveAt = 0.0;
			Config cur, base;
			{
				std::scoped_lock lk{ g_configMutex };
				cur = g_config;  // (now: includes anything found since)
				base = g_baseConfig;
			}
			if (!SaveUserConfig(cur, base)) {
				g_settingsStatus = "Saving failed; see the log";
			}
		}
		ImGui::Render();

		static bool panelWasShowing = false;
		ImGuiVRHelperPluginAPI::PanelHandle panel{};
		if (api->GetPanel(g_settings.Id(), &panel) && panel.rtv) {
			ImDrawData* dd = ImGui::GetDrawData();
			if (dd && dd->Valid && dd->CmdLists.Size > 0) {
				ID3D11RenderTargetView* prevRTV = nullptr;
				ID3D11DepthStencilView* prevDSV = nullptr;
				a_ctx->OMGetRenderTargets(1, &prevRTV, &prevDSV);
				D3D11_VIEWPORT prevViewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
				UINT           prevViewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
				a_ctx->RSGetViewports(&prevViewportCount, prevViewports);

				D3D11_VIEWPORT vp{};
				vp.Width = static_cast<float>(panel.width);
				vp.Height = static_cast<float>(panel.height);
				vp.MaxDepth = 1.0f;
				a_ctx->RSSetViewports(1, &vp);
				ID3D11RenderTargetView* rtv = panel.rtv;
				a_ctx->OMSetRenderTargets(1, &rtv, nullptr);
				const float clear[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
				a_ctx->ClearRenderTargetView(rtv, clear);
				ImGui_ImplDX11_RenderDrawData(dd);

				a_ctx->OMSetRenderTargets(1, &prevRTV, prevDSV);
				if (prevViewportCount > 0) {
					a_ctx->RSSetViewports(prevViewportCount, prevViewports);
				}
				if (prevRTV) {
					prevRTV->Release();
				}
				if (prevDSV) {
					prevDSV->Release();
				}
				panelWasShowing = true;
			} else if (panelWasShowing) {
				const float clear[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
				a_ctx->ClearRenderTargetView(panel.rtv, clear);
				panelWasShowing = false;
			}
		}

		ImGui::SetCurrentContext(prev);
	}

	// ---- DIAGNOSTIC: the vanilla HUD meshes' panels ------------------------
	//
	// Each vanilla HUD mesh is made of flat panels, each showing one
	// rectangle of the HUD texture (its UVs). This reads a mesh's triangles
	// and logs every panel (a connected group of triangles) with its UV
	// rectangle and position, so we can see which panel shows the subtitles.
	// Read only; nothing is changed. Runs on the render thread when the debug
	// button is pressed.
	float HalfToFloat(std::uint16_t a_h)
	{
		const std::uint32_t sign = (a_h & 0x8000u) << 16;
		std::uint32_t       exp = (a_h >> 10) & 0x1F;
		std::uint32_t       mant = a_h & 0x3FF;
		std::uint32_t       bits;
		if (exp == 0) {
			if (mant == 0) {
				bits = sign;
			} else {  // subnormal
				exp = 127 - 15 + 1;
				while ((mant & 0x400) == 0) {
					mant <<= 1;
					--exp;
				}
				mant &= 0x3FF;
				bits = sign | (exp << 23) | (mant << 13);
			}
		} else if (exp == 31) {
			bits = sign | 0x7F800000u | (mant << 13);
		} else {
			bits = sign | ((exp + 127 - 15) << 23) | (mant << 13);
		}
		float f;
		std::memcpy(&f, &bits, sizeof(f));
		return f;
	}

	// Copies a GPU buffer into memory the CPU can read.
	std::vector<std::uint8_t> ReadGpuBuffer(ID3D11Device* a_device, ID3D11DeviceContext* a_ctx, ID3D11Buffer* a_buffer)
	{
		std::vector<std::uint8_t> out;
		if (!a_buffer) {
			return out;
		}
		D3D11_BUFFER_DESC desc{};
		a_buffer->GetDesc(&desc);
		D3D11_BUFFER_DESC sd{};
		sd.ByteWidth = desc.ByteWidth;
		sd.Usage = D3D11_USAGE_STAGING;
		sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		ID3D11Buffer* staging = nullptr;
		if (FAILED(a_device->CreateBuffer(&sd, nullptr, &staging))) {
			return out;
		}
		a_ctx->CopyResource(staging, a_buffer);
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(a_ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped))) {
			out.assign(static_cast<const std::uint8_t*>(mapped.pData), static_cast<const std::uint8_t*>(mapped.pData) + desc.ByteWidth);
			a_ctx->Unmap(staging, 0);
		}
		staging->Release();
		return out;
	}

	void DumpMeshPanels(ID3D11Device* a_device, ID3D11DeviceContext* a_ctx)
	{
		auto* root = GetVrRoot();
		if (!root) {
			return;
		}
		const std::pair<const char*, const char*> meshes[] = {
			{ "Info panel", "UprightHmdNode/skyVR_HMD_info.nif|skyVR_HUD01/@geometry" },
			{ "Compass", "UprightHmdNode/skyVR_HMD_info.nif|skyVR_HUD01/@node/@geometry" },
		};
		for (const auto& [name, path] : meshes) {
			logger::info("---- {} mesh panels ({}) ----", name, path);
			auto* obj = FindNode(root, path);
			auto* shape = obj ? obj->AsTriShape() : nullptr;
			if (!shape) {
				logger::info("  not found, or not a triangle mesh");
				continue;
			}
			auto&       geo = shape->GetGeometryRuntimeData();
			auto*       rd = geo.rendererData;
			auto        desc = geo.vertexDesc;
			const auto& ts = shape->GetTrishapeRuntimeData();
			const std::uint32_t triangles = ts.triangleCount;
			const std::uint32_t vertices = ts.vertexCount;
			const std::uint32_t stride = desc.GetSize();
			const std::uint32_t uvOffset = desc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_TEXCOORD0);
			const bool          hasUv = desc.HasFlag(RE::BSGraphics::Vertex::VF_UV);
			const bool          fullPrecision = desc.HasFlag(RE::BSGraphics::Vertex::VF_FULLPREC);
			logger::info("  {} triangles, {} vertices, {} bytes each (UVs at {}{}), positions {} precision; renderer data {}, "
						 "CPU copies: vertices {}, indices {}",
				triangles, vertices, stride, uvOffset, hasUv ? "" : ", but no UVs!", fullPrecision ? "full" : "half",
				rd ? "yes" : "no", rd && rd->rawVertexData ? "yes" : "no", rd && rd->rawIndexData ? "yes" : "no");
			if (!rd || !hasUv || stride == 0) {
				continue;
			}

			// Vertex and index data: the CPU copies if the game kept them,
			// otherwise read back from the graphics card.
			std::vector<std::uint8_t>  vdata;
			std::vector<std::uint16_t> idata;
			if (rd->rawVertexData) {
				vdata.assign(rd->rawVertexData, rd->rawVertexData + static_cast<std::size_t>(vertices) * stride);
			} else {
				vdata = ReadGpuBuffer(a_device, a_ctx, reinterpret_cast<ID3D11Buffer*>(rd->vertexBuffer));
			}
			if (rd->rawIndexData) {
				idata.assign(rd->rawIndexData, rd->rawIndexData + static_cast<std::size_t>(triangles) * 3);
			} else {
				const auto bytes = ReadGpuBuffer(a_device, a_ctx, reinterpret_cast<ID3D11Buffer*>(rd->indexBuffer));
				idata.resize(bytes.size() / 2);
				std::memcpy(idata.data(), bytes.data(), idata.size() * 2);
			}
			if (vdata.size() < static_cast<std::size_t>(vertices) * stride || idata.size() < static_cast<std::size_t>(triangles) * 3) {
				logger::info("  couldn't read the mesh data ({} vertex bytes, {} indices)", vdata.size(), idata.size());
				continue;
			}

			auto uvOf = [&](std::uint32_t v) {
				const auto* p = vdata.data() + static_cast<std::size_t>(v) * stride + uvOffset;
				std::uint16_t u, w;
				std::memcpy(&u, p, 2);
				std::memcpy(&w, p + 2, 2);
				return std::pair{ HalfToFloat(u), HalfToFloat(w) };
			};
			auto posOf = [&](std::uint32_t v) {
				const auto* p = vdata.data() + static_cast<std::size_t>(v) * stride;
				float       xyz[3];
				if (uvOffset >= 12) {  // three floats before the UVs
					std::memcpy(xyz, p, sizeof(xyz));
				} else {
					for (int k = 0; k < 3; ++k) {
						std::uint16_t h;
						std::memcpy(&h, p + 2 * k, 2);
						xyz[k] = HalfToFloat(h);
					}
				}
				return std::array<float, 3>{ xyz[0], xyz[1], xyz[2] };
			};

			// Panels: groups of triangles joined by shared vertices.
			std::vector<std::uint32_t> parent(vertices);
			std::iota(parent.begin(), parent.end(), 0u);
			std::function<std::uint32_t(std::uint32_t)> findSet = [&](std::uint32_t a) {
				while (parent[a] != a) {
					parent[a] = parent[parent[a]];
					a = parent[a];
				}
				return a;
			};
			for (std::uint32_t t = 0; t < triangles; ++t) {
				const std::uint32_t a = idata[t * 3], b = idata[t * 3 + 1], c = idata[t * 3 + 2];
				if (a >= vertices || b >= vertices || c >= vertices) {
					continue;
				}
				parent[findSet(b)] = findSet(a);
				parent[findSet(c)] = findSet(a);
			}
			struct Panel
			{
				std::uint32_t        triangles = 0;
				float                u0 = 1e9f, v0 = 1e9f, u1 = -1e9f, v1 = -1e9f;
				std::array<float, 3> p0{ 1e9f, 1e9f, 1e9f }, p1{ -1e9f, -1e9f, -1e9f };
			};
			std::map<std::uint32_t, Panel> panels;
			for (std::uint32_t t = 0; t < triangles; ++t) {
				const std::uint32_t idx[3] = { idata[t * 3], idata[t * 3 + 1], idata[t * 3 + 2] };
				if (idx[0] >= vertices || idx[1] >= vertices || idx[2] >= vertices) {
					continue;
				}
				auto& pan = panels[findSet(idx[0])];
				++pan.triangles;
				for (const auto v : idx) {
					const auto [u, w] = uvOf(v);
					pan.u0 = (std::min)(pan.u0, u);
					pan.v0 = (std::min)(pan.v0, w);
					pan.u1 = (std::max)(pan.u1, u);
					pan.v1 = (std::max)(pan.v1, w);
					const auto p = posOf(v);
					for (int k = 0; k < 3; ++k) {
						pan.p0[k] = (std::min)(pan.p0[k], p[k]);
						pan.p1[k] = (std::max)(pan.p1[k], p[k]);
					}
				}
			}
			// The vanilla subtitle area, for comparison.
			constexpr float kSubL = 0.168f, kSubT = 0.733f, kSubR = 0.722f, kSubB = 0.782f;
			int n = 0;
			for (const auto& [key, pan] : panels) {
				const bool coversSubtitles = pan.u0 <= kSubL + 0.02f && pan.u1 >= kSubR - 0.02f && pan.v0 <= kSubT + 0.02f &&
				                             pan.v1 >= kSubB - 0.02f;
				const bool overlapsSubtitles = pan.u0 < kSubR && pan.u1 > kSubL && pan.v0 < kSubB && pan.v1 > kSubT;
				logger::info("  panel {}: {} triangles, UV [{:.3f}, {:.3f}] - [{:.3f}, {:.3f}], position [{:.1f}, {:.1f}, {:.1f}] - "
							 "[{:.1f}, {:.1f}, {:.1f}]{}",
					n++, pan.triangles, pan.u0, pan.v0, pan.u1, pan.v1, pan.p0[0], pan.p0[1], pan.p0[2], pan.p1[0], pan.p1[1],
					pan.p1[2], coversSubtitles ? "  <- covers the subtitle area" : overlapsSubtitles ? "  <- overlaps the subtitle area" : "");
			}
		}
		logger::info("---- end of mesh panels ----");
	}

	// ---- The info panel, trimmed to its subtitles --------------------------
	//
	// The vanilla info panel is one mesh of many flat panels, each showing a
	// rectangle of the HUD texture. To keep only the subtitles, every
	// triangle whose texture rectangle doesn't reach the subtitles' area is
	// collapsed to nothing, by giving the mesh a copy of its triangle list
	// with those triangles' corners all on one vertex. The vertices and the
	// texture are untouched, and the original list is put back when the
	// setting is turned off. Works on any info panel mesh (vanilla, VR HUD
	// UI Reworked...), since it goes by where each panel's texture comes from.
	void TrimInfoPanel(ID3D11Device* a_device, ID3D11DeviceContext* a_ctx, bool a_want)
	{
		static RE::NiPointer<RE::NiAVObject> trimmed;            // the mesh we changed
		static ID3D11Buffer*                 original = nullptr;  // its own triangle list, while ours is in use
		static int                           framesUntilCheck = 0;

		auto restore = [&]() {
			if (trimmed && original) {
				if (auto* shape = trimmed->AsTriShape(); shape && shape->GetGeometryRuntimeData().rendererData) {
					auto* rd = shape->GetGeometryRuntimeData().rendererData;
					auto* ours = reinterpret_cast<ID3D11Buffer*>(rd->indexBuffer);
					rd->indexBuffer = reinterpret_cast<REX::W32::ID3D11Buffer*>(original);
					if (ours) {
						ours->Release();
					}
					original = nullptr;
					logger::info("Info panel: full panel restored");
				}
			}
			if (original) {
				original->Release();  // its mesh is gone
				original = nullptr;
			}
			trimmed.reset();
			std::scoped_lock lk{ g_subtitleGeomMutex };
			g_subtitleGeom = {};
		};

		if (!a_want) {
			if (trimmed) {
				restore();
			}
			return;
		}
		// Look for the mesh about twice a second (it can be reloaded).
		if (--framesUntilCheck > 0) {
			return;
		}
		framesUntilCheck = 45;

		auto* root = GetVrRoot();
		auto* obj = root ? FindNode(root, "UprightHmdNode/skyVR_HMD_info.nif|skyVR_HUD01/@geometry") : nullptr;
		if (obj == trimmed.get() && trimmed && trimmed->parent) {
			return;  // already done
		}
		if (trimmed) {
			restore();  // a different (reloaded) mesh: forget the old one
		}
		auto* shape = obj ? obj->AsTriShape() : nullptr;
		auto* rd = shape ? shape->GetGeometryRuntimeData().rendererData : nullptr;
		if (!rd || !rd->indexBuffer) {
			return;
		}
		auto       desc = shape->GetGeometryRuntimeData().vertexDesc;
		const auto& ts = shape->GetTrishapeRuntimeData();
		const std::uint32_t triangles = ts.triangleCount, vertices = ts.vertexCount;
		const std::uint32_t stride = desc.GetSize();
		const std::uint32_t uvOffset = desc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_TEXCOORD0);
		if (!desc.HasFlag(RE::BSGraphics::Vertex::VF_UV) || stride == 0) {
			return;
		}
		std::vector<std::uint8_t> vdata;
		if (rd->rawVertexData) {
			vdata.assign(rd->rawVertexData, rd->rawVertexData + static_cast<std::size_t>(vertices) * stride);
		} else {
			vdata = ReadGpuBuffer(a_device, a_ctx, reinterpret_cast<ID3D11Buffer*>(rd->vertexBuffer));
		}
		std::vector<std::uint16_t> idata;
		{
			const auto bytes = ReadGpuBuffer(a_device, a_ctx, reinterpret_cast<ID3D11Buffer*>(rd->indexBuffer));
			idata.resize(bytes.size() / 2);
			std::memcpy(idata.data(), bytes.data(), idata.size() * 2);
		}
		if (vdata.size() < static_cast<std::size_t>(vertices) * stride || idata.size() < static_cast<std::size_t>(triangles) * 3) {
			logger::warn("Info panel: couldn't read its mesh, so it's left as it is");
			return;
		}

		// The subtitles' area of the HUD texture (where the HUD movie draws
		// them, with some margin for long lines).
		constexpr float kL = 0.10f, kT = 0.72f, kR = 0.90f, kB = 0.80f;
		auto uvOf = [&](std::uint32_t v) {
			const auto*   p = vdata.data() + static_cast<std::size_t>(v) * stride + uvOffset;
			std::uint16_t u, w;
			std::memcpy(&u, p, 2);
			std::memcpy(&w, p + 2, 2);
			return std::pair{ HalfToFloat(u), HalfToFloat(w) };
		};
		// Positions come first in each vertex: three floats when the UVs start
		// 12 or more bytes in, three half floats otherwise.
		auto posOf = [&](std::uint32_t v) {
			const auto*  p = vdata.data() + static_cast<std::size_t>(v) * stride;
			RE::NiPoint3 out;
			if (uvOffset >= 12) {
				std::memcpy(&out.x, p, 4);
				std::memcpy(&out.y, p + 4, 4);
				std::memcpy(&out.z, p + 8, 4);
			} else {
				std::uint16_t h[3];
				std::memcpy(h, p, 6);
				out = { HalfToFloat(h[0]), HalfToFloat(h[1]), HalfToFloat(h[2]) };
			}
			return out;
		};
		RE::NiPoint3  lo{ 1e30f, 1e30f, 1e30f }, hi{ -1e30f, -1e30f, -1e30f };
		std::uint32_t kept = 0;
		for (std::uint32_t t = 0; t < triangles; ++t) {
			std::uint16_t* tri = &idata[t * 3];
			if (tri[0] >= vertices || tri[1] >= vertices || tri[2] >= vertices) {
				continue;
			}
			float u0 = 1e9f, v0 = 1e9f, u1 = -1e9f, v1 = -1e9f;
			for (int k = 0; k < 3; ++k) {
				const auto [u, w] = uvOf(tri[k]);
				u0 = (std::min)(u0, u);
				v0 = (std::min)(v0, w);
				u1 = (std::max)(u1, u);
				v1 = (std::max)(v1, w);
			}
			if (u0 < kR && u1 > kL && v0 < kB && v1 > kT) {
				++kept;
				for (int k = 0; k < 3; ++k) {
					const auto p = posOf(tri[k]);
					lo = { (std::min)(lo.x, p.x), (std::min)(lo.y, p.y), (std::min)(lo.z, p.z) };
					hi = { (std::max)(hi.x, p.x), (std::max)(hi.y, p.y), (std::max)(hi.z, p.z) };
				}
			} else {
				tri[1] = tri[0];  // collapsed: drawn as nothing
				tri[2] = tri[0];
			}
		}
		if (kept == 0) {
			logger::warn("Info panel: no subtitles panel found, so it's left as it is");
			return;
		}

		// Our triangle list, the same size as the original.
		D3D11_BUFFER_DESC bd{};
		reinterpret_cast<ID3D11Buffer*>(rd->indexBuffer)->GetDesc(&bd);
		D3D11_BUFFER_DESC nd{};
		nd.ByteWidth = bd.ByteWidth;
		nd.Usage = D3D11_USAGE_DEFAULT;
		nd.BindFlags = D3D11_BIND_INDEX_BUFFER;
		std::vector<std::uint8_t> bytes(bd.ByteWidth, 0);
		std::memcpy(bytes.data(), idata.data(), (std::min)(bytes.size(), idata.size() * 2));
		D3D11_SUBRESOURCE_DATA init{ bytes.data(), 0, 0 };
		ID3D11Buffer*          ours = nullptr;
		if (FAILED(a_device->CreateBuffer(&nd, &init, &ours)) || !ours) {
			logger::warn("Info panel: couldn't create its trimmed triangle list");
			return;
		}
		original = reinterpret_cast<ID3D11Buffer*>(rd->indexBuffer);  // keep the game's reference
		rd->indexBuffer = reinterpret_cast<REX::W32::ID3D11Buffer*>(ours);
		trimmed.reset(obj);
		{
			std::scoped_lock lk{ g_subtitleGeomMutex };
			g_subtitleGeom = { obj, { (lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f }, hi.z - lo.z };
		}
		logger::info("Info panel: trimmed to its subtitles ({} of {} triangles kept); subtitles span [{:.1f}, {:.1f}, {:.1f}] - "
					 "[{:.1f}, {:.1f}, {:.1f}]",
			kept, triangles, lo.x, lo.y, lo.z, hi.x, hi.y, hi.z);
	}

	void RenderHudPanel(IDXGISwapChain* a_swapChain)
	{
		if (!g_planes[0].IsConnected() && !g_settings.IsConnected()) {
			return;
		}

		// Settings the render thread needs.
		const auto         snapshot = ConfigSnapshot();
		const Config&      cfg = *snapshot;
		const int          menuKey = cfg.menuKey;
		const bool         hideInMenus = cfg.hideInMenus;
		const std::string& activeWhen = cfg.activeWhen;
		const auto&        planes = cfg.planes;

		const bool editMode = g_editMode;
		// Only the selected element's name is needed (for its edit-mode label).
		const std::size_t selected = cfg.elements.empty() ? 0 : g_selected % cfg.elements.size();
		const std::string selectedName =
			cfg.elements.empty() ? std::string{} : DisplayName(cfg.elements[selected].path, cfg.elements[selected].label);

		// Where each plane is this frame: the player's settings, another
		// mod's override, or partway between (animating). Sent to the helper
		// whenever it changes.
		std::array<PlaneNow, kPlaneCount> planeNow;
		{
			static std::array<std::pair<float, float>, kPlaneCount> lastSent{};
			const bool                                              dirty = g_panelDirty.exchange(false);
			for (std::size_t i = 0; i < kPlaneCount; ++i) {
				planeNow[i] = EvaluatePlane(i, planes[i]);
				if (g_planes[i].IsConnected() &&
					(dirty || lastSent[i] != std::pair{ planeNow[i].depth, planeNow[i].coverage })) {
					g_planes[i].SetHudPlane(planeNow[i].depth, planeNow[i].coverage);
					lastSent[i] = { planeNow[i].depth, planeNow[i].coverage };
				}
			}
		}

		auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
		if (!renderer) {
			return;
		}
		auto& data = renderer->GetRuntimeData();

		ID3D11Device* device = nullptr;
		if (FAILED(a_swapChain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&device))) || !device) {
			return;
		}
		ID3D11DeviceContext* context = nullptr;
		device->GetImmediateContext(&context);

		if (context && g_meshDumpRequested.exchange(false)) {
			DumpMeshPanels(device, context);  // DIAGNOSTIC: the vanilla meshes' panels
		}
		if (context) {
			TrimInfoPanel(device, context, g_trimInfoPanel.load());
		}

		auto* srv = reinterpret_cast<ID3D11ShaderResourceView*>(
			data.renderTargets[RE::RENDER_TARGET::kHUDMENU].SRV);
		if (!context || !srv) {
			if (context) {
				context->Release();
			}
			device->Release();
			return;
		}

		std::vector<Piece> pieces;
		ShoutMeterState    shout;
		ShoutMeterState    breath;
		std::unordered_map<std::string, ShoutMeterState> custom;
		{
			std::scoped_lock lk{ g_piecesMutex };
			pieces = g_pieces;
			shout = g_shoutMeter;
			breath = g_breathMeter;
			custom = g_customMeters;
		}
		const std::vector<ElementConfig>& elements = cfg.elements;

		// Hidden in the main menu, on loading screens and in the pause menu,
		// unless the settings window is open. Not drawing a plane makes the
		// helper treat it as idle, so it simply disappears.
		bool hideNow = false;
		const bool holdVisible = std::any_of(planeNow.begin(), planeNow.end(), [](const PlaneNow& n) { return n.holdVisible; });
		if (!activeWhen.empty() && !g_menuOpen && !StateRefOn(activeWhen) && !holdVisible) {
			hideNow = true;  // only shown while another mod's condition is on (the visor's down, say)
		}
		g_hudGatedOff = hideNow;  // (the vanilla HUD shows meanwhile: see ApplyVanillaHiding)
		if (hideInMenus && !g_menuOpen && !hideNow) {
			if (auto* ui = RE::UI::GetSingleton()) {
				// Like vanilla, the HUD is hidden whenever a menu that pauses the
				// game is open (inventory, magic, map, journal, skills...). Some
				// of those also draw text into the texture the HUD uses, which
				// our pieces would otherwise pick up. The main menu and loading
				// screens are checked by name as well, to be sure.
				hideNow = ui->GameIsPaused() || ui->IsMenuOpen(RE::MainMenu::MENU_NAME) ||
				          ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME);
			}
		}

		const auto tex = (ImTextureID)(std::uintptr_t)srv;
		for (std::size_t plane = 0; plane < kPlaneCount && !hideNow; ++plane) {
			if (!g_planes[plane].IsConnected()) {
				continue;
			}
			// The main plane is always drawn. The second is only drawn while
			// it has something to show; otherwise the helper treats it as
			// idle and skips it entirely, so it costs nothing.
			if (plane > 0) {
				const bool used = std::any_of(pieces.begin(), pieces.end(), [&](const Piece& p) {
					return p.plane == plane && (p.showing || editMode);
				});
				if (!used) {
					continue;
				}
			}
			g_drawCtx = context;  // for draw callbacks (the meters' frame opacity)
			// Fully faded out (partway through a fade or flicker): not drawn,
			// so the helper skips the plane for that moment.
			// (Times the whole HUD's opacity, applied the same way as a fade.)
			const float planeAlpha = planeNow[plane].alpha * std::clamp(cfg.opacity, 0.1f, 1.0f);
			if (planeAlpha <= 0.0f) {
				continue;
			}
			// The edit-mode label shows the distance actually in use.
			PlaneConfig shownPlane = planes[plane];
			shownPlane.depthMeters = planeNow[plane].depth;
			RenderHudInstrumented(g_planes[plane], g_planeCtx[plane], device, context, [&] {
				DrawPlane(plane, shownPlane, pieces, tex, editMode, selected, selectedName, shout, breath, elements, custom);
				// Fading (or flickering): scale everything just drawn on this
				// plane by its opacity, as one piece.
				if (planeAlpha < 0.999f) {
					auto* dl = ImGui::GetBackgroundDrawList();
					dl->AddCallback(ScaleDrawnByOpacity, const_cast<float*>(&planeAlpha), sizeof(float));
					dl->AddRectFilled(ImVec2(0.0f, 0.0f), kHudSize, IM_COL32_WHITE);
					dl->AddCallback(ImDrawCallback_ResetRenderState, nullptr);
				}
			});
		}

		RenderSettings(device, context, menuKey, cfg.menuShift, cfg.settingsGesture);

		context->Release();
		device->Release();
	}

	// ---- Present hook (runs once per frame on the render thread) ------------

	using PresentFn = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);
	PresentFn g_originalPresent = nullptr;

	HRESULT WINAPI hk_Present(IDXGISwapChain* a_swapChain, UINT a_syncInterval, UINT a_flags)
	{
		RenderHudPanel(a_swapChain);
		return g_originalPresent(a_swapChain, a_syncInterval, a_flags);
	}

	void InstallPresentHook()
	{
		auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
		if (!renderer) {
			logger::error("Renderer not available; Present hook not installed");
			return;
		}

		auto* swapChain = reinterpret_cast<IDXGISwapChain*>(
			renderer->GetRuntimeData().renderWindows[0].swapChain);
		if (!swapChain) {
			logger::error("Swap chain not available; Present hook not installed");
			return;
		}

		// IDXGISwapChain::Present is vtable slot 8. Chaining through the
		// previous entry keeps other mods' Present hooks working.
		auto** vtable = *reinterpret_cast<void***>(swapChain);
		DWORD  oldProtect = 0;
		VirtualProtect(&vtable[8], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect);
		g_originalPresent = reinterpret_cast<PresentFn>(vtable[8]);
		vtable[8] = reinterpret_cast<void*>(&hk_Present);
		VirtualProtect(&vtable[8], sizeof(void*), oldProtect, &oldProtect);

		logger::info("Present hook installed");
	}

	// ---- SKSE lifecycle -----------------------------------------------------

	void ResetApiState();  // below

	void OnExternalMessage(SKSE::MessagingInterface::Message* a_msg);

	void ListenToAllPlugins(const char* a_when)
	{
		const bool ok = SKSE::GetMessagingInterface()->RegisterListener(nullptr, OnExternalMessage);
		if (ok) {
			logger::info("Listening for messages from other plugins ({})", a_when);
		} else {
			logger::error("Couldn't listen for messages from other plugins ({})", a_when);
		}
	}

	void OnMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		switch (a_msg->type) {
		case SKSE::MessagingInterface::kPreLoadGame:
		case SKSE::MessagingInterface::kNewGame:
			ResetApiState();
			break;
		case SKSE::MessagingInterface::kPostLoad:
			// Listen to every plugin again, now that they're all loaded. SKSE
			// only adds a listener for all senders to the lists that exist when
			// it's called, and during loading that's only the plugins loaded so
			// far plus a few spare: plugins loaded after us (Helmet Visor, say)
			// could be missed, depending on how many other plugins are
			// installed. SKSE skips lists we're already in.
			ListenToAllPlugins("after all plugins loaded");
			break;
		case SKSE::MessagingInterface::kPostPostLoad:
			SendFamilyAnnounce(nullptr, false);  // to every plugin: members reply
			for (std::size_t i = 0; i < kPlaneCount; ++i) {
				if (g_planes[i].Connect(kPlaneClientNames[i], Plugin::VERSION,
						ImGuiVRHelperPluginAPI::kClientFlag_HUDMode)) {
					logger::info("Plane {} connected to ImGui VR Helper as \"{}\" (per-client plane: {})", i,
						kPlaneClientNames[i], g_planes[i].HasHudPlane());
				} else if (!ImGuiVRHelperPluginAPI::IsHelperInstalled()) {
					logger::error("ImGui VR Helper not found; is it installed and enabled?");
					break;
				} else {
					logger::error("ImGui VR Helper rejected plane {} (\"{}\")", i, kPlaneClientNames[i]);
				}
			}
			if (g_settings.Connect("HMD HUD settings", Plugin::VERSION,
					ImGuiVRHelperPluginAPI::kClientFlag_RendersOnFocus)) {
				logger::info("Settings window registered with ImGui VR Helper");
			}
			break;
		case SKSE::MessagingInterface::kDataLoaded:
			if (auto* input = RE::BSInputDeviceManager::GetSingleton()) {
				input->AddEventSink(&g_inputSink);
				logger::info("Listening for VR controller buttons");
			}
			InstallHudHook();
			InstallPresentHook();
			break;
		default:
			break;
		}
	}
}

namespace
{
	// Every save load (and new game): switch every state off, return every
	// plane to the player's settings at once, and hide every custom meter, so
	// mods only have to send what differs in the loaded game. Done at SKSE's
	// kPreLoadGame, before any plugin hears the load has finished, so what
	// they send afterwards always counts.
	void ResetApiState()
	{
		{
			std::scoped_lock lk{ g_conditionsMutex };
			for (auto& c : g_conditions) {
				c.active = false;
			}
		}
		{
			std::scoped_lock lk{ g_overrideMutex };
			for (std::size_t p = 0; p < kPlaneCount; ++p) {
				g_planeOverrides[p] = PlaneOverrideState{};
				g_transitions[p] = PlaneTransition{};
				g_shownDepth[p] = 0.0f;
				g_shownCoverage[p] = 0.0f;
			}
		}
		{
			std::scoped_lock lk{ g_meterMutex };
			for (auto& [id, m] : g_meterValues) {
				m.visible = false;
				m.flashing = false;
			}
		}
		g_panelDirty = true;
		logger::info("Game loading: states off, planes back to their settings, meters hidden until set");
	}

	// Messages from other plugins (see HMDHUD_API.h). Data is copied here;
	// the sender's buffer can go away as soon as Dispatch returns.
	void OnExternalMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		if (!a_msg || !a_msg->data) {
			return;
		}
		auto safeString = [](const char* a_text, std::size_t a_max) { return std::string(a_text, strnlen(a_text, a_max)); };

		// Ours (HMDHUD_API.h, 0x484843xx) and the settings family's
		// (0x555653xx): logged, so a missing message is easy to spot. Meter
		// updates can come every frame, so only at debug level.
		if ((a_msg->type & 0xFFFFFF00) == 0x48484300 || (a_msg->type & 0xFFFFFF00) == 0x55565300) {
			const char* sender = a_msg->sender ? a_msg->sender : "(unknown)";
			if (a_msg->type == HMDHUD::kSetMeter) {
				logger::debug("Message 0x{:08X} from {}", a_msg->type, sender);
			} else {
				logger::info("Message 0x{:08X} from {}", a_msg->type, sender);
			}
		}

		// The settings family (Uvi_ImGuiVR_Settings.h).
		if (a_msg->type == UviImGuiVRSettings::kAnnounce && a_msg->dataLen >= sizeof(UviImGuiVRSettings::Announce)) {
			const auto*       in = static_cast<const UviImGuiVRSettings::Announce*>(a_msg->data);
			const std::string id = safeString(in->id, sizeof(in->id));
			if (id.empty() || id == Plugin::NAME) {
				return;  // nameless, or our own broadcast
			}
			std::string label = safeString(in->label, sizeof(in->label));
			if (label.empty()) {
				label = id;
			}
			const std::string parent = safeString(in->parent, sizeof(in->parent));
			bool              isNew = false;
			{
				std::scoped_lock lk{ g_familyMutex };
				auto it = std::find_if(g_family.begin(), g_family.end(), [&](const FamilyMember& m) { return m.id == id; });
				if (it == g_family.end()) {
					g_family.push_back({ id, label, in->gestureHand, parent });
					isNew = true;
				} else {
					it->label = label;
					it->gestureHand = in->gestureHand;
					it->parent = parent;
				}
				std::sort(g_family.begin(), g_family.end(),
					[](const FamilyMember& a, const FamilyMember& b) { return a.label < b.label; });
			}
			if (isNew) {
				logger::info("Settings family: {} (\"{}\"){}{}", id, label, parent.empty() ? "" : ", adds to " + parent,
					in->gestureHand != UviImGuiVRSettings::kGestureNone ? ", shares the settings gesture" : "");
			}
			if (!in->reply) {
				SendFamilyAnnounce(id.c_str(), true);  // so it knows about us too
			}
			return;
		}
		if (a_msg->type == UviImGuiVRSettings::kOpenSettings) {
			g_openRequested = true;
			return;
		}

		if (a_msg->type == HMDHUD::kSetMeter && a_msg->dataLen >= sizeof(HMDHUD::MeterUpdate)) {
			const auto* in = static_cast<const HMDHUD::MeterUpdate*>(a_msg->data);
			UpdateMeterValue(safeString(in->id, sizeof(in->id)), safeString(in->label, sizeof(in->label)),
				in->value >= 0.0f ? std::optional<float>(in->value) : std::nullopt, in->flashing, in->visible);
			return;
		}
		if (a_msg->type == HMDHUD::kRegisterState && a_msg->dataLen >= sizeof(HMDHUD::RegisterState)) {
			const auto*       in = static_cast<const HMDHUD::RegisterState*>(a_msg->data);
			const std::string id = safeString(in->id, sizeof(in->id));
			if (id.empty()) {
				return;
			}
			std::string on = safeString(in->labelOn, sizeof(in->labelOn));
			std::string off = safeString(in->labelOff, sizeof(in->labelOff));
			if (on.empty()) {
				on = id;
			}
			const std::string owner = a_msg->sender ? a_msg->sender : "";
			{
				std::scoped_lock lk{ g_conditionsMutex };
				auto it = std::find_if(g_conditions.begin(), g_conditions.end(), [&](const Condition& c) { return c.id == id; });
				if (it == g_conditions.end()) {
					g_conditions.push_back({ id, on, false, off, owner });  // states start off
				} else {
					it->label = on;  // re-registering keeps the current on/off
					it->labelOff = off;
					it->owner = owner;
				}
			}
			logger::info("State registered by {}: {} (on: \"{}\", off: \"{}\")", owner.empty() ? "?" : owner, id, on,
				off.empty() ? "not " + on : off);
			return;
		}
		if (a_msg->type == HMDHUD::kSetState && a_msg->dataLen >= sizeof(HMDHUD::SetState)) {
			const auto*       in = static_cast<const HMDHUD::SetState*>(a_msg->data);
			const std::string id = safeString(in->id, sizeof(in->id));
			{
				std::scoped_lock lk{ g_conditionsMutex };
				auto it = std::find_if(g_conditions.begin(), g_conditions.end(), [&](const Condition& c) { return c.id == id; });
				if (it == g_conditions.end()) {
					return;  // not registered
				}
				it->active = in->on;
			}
			// Planes: switching on moves the planes it names; switching off
			// returns every plane this state holds to the player's settings.
			const auto cfg = ConfigSnapshot();
			const bool gated = cfg->activeWhen == id;  // the HUD only shows while this state is on
			std::scoped_lock lk{ g_overrideMutex };
			for (std::size_t p = 0; p < kPlaneCount; ++p) {
				auto&      o = g_planeOverrides[p];
				const auto [pd, pc] = PlayerPlane(cfg->planes[p]);
				if (in->on) {
					const float depth = in->planeDepth[p] > 0.0f ? std::clamp(in->planeDepth[p], 0.2f, 5.0f) : 0.0f;
					const float coverage = in->planeCoverage[p] > 0.0f ? std::clamp(in->planeCoverage[p], 0.2f, 1.6f) : 0.0f;
					if (depth <= 0.0f && coverage <= 0.0f) {
						continue;  // this state doesn't move this plane
					}
					if (o.owner != id) {
						logger::info("State {} took over HUD plane {}{}", id, p, o.owner.empty() ? "" : " (from " + o.owner + ")");
					}
					o.owner = id;
					o.depth = depth;
					o.coverage = coverage;
					StartTransitionLocked(p, depth > 0.0f ? depth : pd, coverage > 0.0f ? coverage : pc, in->animation,
						in->durationSeconds, false, cfg->planes[p], gated);
				} else if (o.owner == id) {
					o = PlaneOverrideState{};
					StartTransitionLocked(p, pd, pc, in->animation, in->durationSeconds, true, cfg->planes[p], gated);
					logger::info("State {} released HUD plane {}", id, p);
				}
			}
			g_panelDirty = true;
			return;
		}
	}
}

namespace
{
	// Papyrus functions for custom meters: script HeadLockedHUD (shipped as
	// HeadLockedHUD.psc / .pex). All global; ids are strings of the mod's
	// choosing, and the meter's element is "@meter:<id>".
	void PapRegisterMeter(RE::StaticFunctionTag*, RE::BSFixedString a_id, RE::BSFixedString a_label)
	{
		UpdateMeterValue(a_id.c_str() ? a_id.c_str() : "", std::string(a_label.c_str() ? a_label.c_str() : ""), std::nullopt,
			std::nullopt, std::nullopt);
	}
	void PapSetMeter(RE::StaticFunctionTag*, RE::BSFixedString a_id, float a_value)
	{
		UpdateMeterValue(a_id.c_str() ? a_id.c_str() : "", std::nullopt, a_value, std::nullopt, std::nullopt);
	}
	void PapSetMeterFlashing(RE::StaticFunctionTag*, RE::BSFixedString a_id, bool a_flashing)
	{
		UpdateMeterValue(a_id.c_str() ? a_id.c_str() : "", std::nullopt, std::nullopt, a_flashing, std::nullopt);
	}
	void PapSetMeterVisible(RE::StaticFunctionTag*, RE::BSFixedString a_id, bool a_visible)
	{
		UpdateMeterValue(a_id.c_str() ? a_id.c_str() : "", std::nullopt, std::nullopt, std::nullopt, a_visible);
	}

	bool RegisterPapyrus(RE::BSScript::IVirtualMachine* a_vm)
	{
		constexpr auto kScript = "HeadLockedHUD"sv;
		a_vm->RegisterFunction("RegisterMeter"sv, kScript, PapRegisterMeter);
		a_vm->RegisterFunction("SetMeter"sv, kScript, PapSetMeter);
		a_vm->RegisterFunction("SetMeterFlashing"sv, kScript, PapSetMeterFlashing);
		a_vm->RegisterFunction("SetMeterVisible"sv, kScript, PapSetMeterVisible);
		logger::info("Papyrus functions registered (HeadLockedHUD)");
		return true;
	}
}

// SKSEVR uses the older plugin interface and refuses any DLL without this
// export. CommonLib's template normally generates it, but that generated file
// is not being compiled in this project, so it is defined here by hand.
// If the template is fixed later, delete this function to avoid a
// "multiply defined" linker error.
extern "C" __declspec(dllexport) bool SKSEPlugin_Query(const SKSE::QueryInterface* a_skse, SKSE::PluginInfo* a_info)
{
	a_info->infoVersion = SKSE::PluginInfo::kVersion;
	a_info->name = "SkyrimVR-HMD_HUD";
	a_info->version = 1.1;  // major version, for SKSE's plugin list

	return !a_skse->IsEditor();
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	SKSE::Init(a_skse);
	InitializeLog();
	logger::info("{} {} loaded"sv, Plugin::NAME, Plugin::VERSION);

	if (!REL::Module::IsVR()) {
		logger::info("Not running Skyrim VR; doing nothing");
		return true;
	}

	LoadConfig();
	if (!SKSE::GetMessagingInterface()->RegisterListener(OnMessage)) {
		logger::error("Couldn't listen for SKSE's messages");
	}
	// Other plugins (HMDHUD_API.h, the settings family). Again at kPostLoad,
	// to catch plugins loaded after this one.
	ListenToAllPlugins("while loading");
	if (auto* papyrus = SKSE::GetPapyrusInterface()) {
		papyrus->Register(RegisterPapyrus);  // HeadLockedHUD.psc
	}
	return true;
}