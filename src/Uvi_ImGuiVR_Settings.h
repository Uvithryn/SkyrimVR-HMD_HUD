#pragma once

// This header is dedicated to the public domain under CC0 1.0
// (https://creativecommons.org/publicdomain/zero/1.0/): copy it, change it and
// include it in any mod, under any license, with no conditions. It is separate
// from the GPL-3.0 license of the plugin it comes with.

// Uvi_ImGuiVR_Settings: a shared interface that links the settings windows of
// Uvithryn's ImGui VR Helper mods (and any other mod that joins in), protocol
// version 1.
//
// Members of the family:
//   - know about each other, whatever order SKSE loads them in;
//   - show buttons for other members in their settings window, each of which
//     closes their own window and opens that member's;
//   - can name a parent: a mod that adds to another (extra settings for the
//     HUD, a companion to a visor mod) names that mod as its parent, and is
//     only offered from within its family branch. Mods with no parent are
//     top-level and offered from every menu;
//   - share one gesture for opening settings (hold both hands near your face
//     and press grip four times). With only one gesture member installed,
//     either hand's grip opens it. With two, each uses its own preferred
//     hand: a helmet visor mod the off hand, the head-locked HUD the main
//     hand (main and off hand follow the game's left-handed mode).
//
// To join (from an SKSE plugin):
//   1. Register a listener for messages from all plugins, in SKSE's kPostLoad
//      message (when every plugin has loaded):
//          SKSE::GetMessagingInterface()->RegisterListener(nullptr, YourCallback);
//      Not only while your plugin loads: SKSE then adds you to the lists of
//      the plugins loaded so far plus a few spare, so messages from plugins
//      loaded after yours can be lost, depending on how many are installed.
//      (Registering at both times is fine; SKSE skips duplicates.)
//   2. After SKSE's kPostPostLoad message, broadcast an Announce to everyone:
//          UviImGuiVRSettings::Announce a{};
//          strncpy_s(a.id, "YourPluginName", _TRUNCATE);   // your SKSE plugin name
//          strncpy_s(a.label, "Your mod", _TRUNCATE);       // its button in other menus
//          strncpy_s(a.parent, "", _TRUNCATE);              // the id of the mod you add to, if any
//          a.gestureHand = UviImGuiVRSettings::kGestureNone; // most mods
//          SKSE::GetMessagingInterface()->Dispatch(UviImGuiVRSettings::kAnnounce, &a, sizeof(a), nullptr);
//   3. When you receive an Announce (not a reply, and not your own) from a
//      member you don't know yet, remember it, and reply with your own
//      Announce (reply = true) sent to its id:
//          Dispatch(kAnnounce, &yours, sizeof(yours), theirs.id);
//      Remember members from replies too.
//   4. In your settings window, show a button for each member that's
//      related to you, in this order (each group sorted by label, and no
//      member twice):
//        a. your parents: your parent, its parent, and so on;
//        b. your children: members that name you as their parent;
//        c. your siblings: members with the same parent as you (only if you
//           have a parent; top-level members are covered next);
//        d. every top-level member (no parent).
//      Other members' children aren't shown; they're offered from their
//      parent's menu. When a button is clicked, close your window and send
//      an OpenSettings to that member:
//          UviImGuiVRSettings::OpenSettings o{};
//          strncpy_s(o.from, "YourPluginName", _TRUNCATE);
//          Dispatch(UviImGuiVRSettings::kOpenSettings, &o, sizeof(o), member.id);
//   5. When you receive an OpenSettings, open your settings window.
//
// Messages are handled immediately and their data copied, so stack structs
// are fine. Ignore messages whose version is higher than you understand only
// if their layout differs; version 1 structs are only ever extended at the end.

#include <cstdint>

namespace UviImGuiVRSettings
{
	inline constexpr std::uint32_t kProtocolVersion = 1;

	enum MessageType : std::uint32_t
	{
		kAnnounce = 0x55565301,      // data: Announce
		kOpenSettings = 0x55565302,  // data: OpenSettings
	};

	// Which hand a member uses for the shared gesture when another gesture
	// member is installed too. Members that don't use the gesture say none.
	enum GestureHand : std::uint32_t
	{
		kGestureNone = 0,
		kGestureOffHand = 1,   // a helmet visor mod
		kGestureMainHand = 2,  // the head-locked HUD
	};

	struct Announce
	{
		std::uint32_t version = kProtocolVersion;
		char          id[64]{};     // the member's SKSE plugin name (messages are sent to it)
		char          label[64]{};  // its button in other members' settings windows
		std::uint32_t gestureHand = kGestureNone;
		bool          reply = false;  // true when answering another member's announcement
		char          parent[64]{};   // the id of the member this one adds to; empty for a top-level mod
	};

	struct OpenSettings
	{
		std::uint32_t version = kProtocolVersion;
		char          from[64]{};  // the member asking (its SKSE plugin name)
	};
}
