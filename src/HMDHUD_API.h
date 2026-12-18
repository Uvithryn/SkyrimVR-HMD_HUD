#pragma once

// This header is dedicated to the public domain under CC0 1.0
// (https://creativecommons.org/publicdomain/zero/1.0/): copy it, change it and
// include it in any mod, under any license, with no conditions. It is separate
// from the GPL-3.0 license of the plugin it comes with.

// HMD HUD (SkyrimVR-HMD_HUD) plugin interface, version 1.
//
// STATES
//
// Another SKSE plugin (a helmet visor mod, say) can add a state to this HUD:
// a single on/off value with a name for each side, such as "Visor down" (on)
// and "Visor up" (off). Once a state is registered, players can use it in
// the HUD's settings window to:
//   - show the whole HUD only while it's on;
//   - show individual elements "While: Visor down" or "While: Visor up";
//   - hide vanilla HUD meshes only while it's on.
// If the plugin that registered a state isn't installed, anything set up
// with that state behaves as if it were on, so layouts still work without it.
//
// A state can also move the HUD's planes while it's on: switching it on can
// say where a plane should go (and how to get there), and switching it off
// always returns those planes to the player's own settings, animated the same
// way the message says.
//
// Usage, from your plugin. Register once, after SKSE's kPostLoad message
// (e.g. at kPostPostLoad):
//
//     HMDHUD::RegisterState reg{};
//     strncpy_s(reg.id, "visorDown", _TRUNCATE);       // stable: players' settings use it
//     strncpy_s(reg.labelOn, "Visor down", _TRUNCATE);
//     strncpy_s(reg.labelOff, "Visor up", _TRUNCATE);
//     SKSE::GetMessagingInterface()->Dispatch(HMDHUD::kRegisterState, &reg, sizeof(reg), HMDHUD::kPluginName);
//
// Then whenever it changes:
//
//     HMDHUD::SetState s{};
//     strncpy_s(s.id, "visorDown", _TRUNCATE);
//     s.on = true;
//     s.planeDepth[HMDHUD::kMainPlane] = 0.25f;  // bring the main plane in (0: leave it alone)
//     s.animation = HMDHUD::kAnimFade;           // how the planes move
//     s.durationSeconds = 1.5f;
//     SKSE::GetMessagingInterface()->Dispatch(HMDHUD::kSetState, &s, sizeof(s), HMDHUD::kPluginName);
//
//     // ...and later, off: any planes it moved go back, the same way.
//     s.on = false;
//     SKSE::GetMessagingInterface()->Dispatch(HMDHUD::kSetState, &s, sizeof(s), HMDHUD::kPluginName);
//
// Plane changes: planeDepth and planeCoverage, per plane, are the distance
// (0.2 to 5 meters) and size (0.2 to 1.6) while the state is on; 0 leaves
// that setting alone. They're ignored when switching off. If two states move
// the same plane, the one switched on most recently wins.
//
// Animations: the HUD animates from wherever the plane is now (even partway
// through another animation):
//   kAnimNone     it moves at once;
//   kAnimSlide    it slides there over durationSeconds;
//   kAnimFade     it fades out, moves, and fades back in, over durationSeconds
//                 in total;
//   kAnimFlicker  it fades out over half a second, moves, and flickers back
//                 on like an old fluorescent tube (durationSeconds is unused).
// If the player shows the HUD only while this state is on, fade and flicker
// skip the half at the player's own distance: switching on, the HUD appears
// straight at your distance; switching off, it fades or flickers out there
// and stays hidden.
//
// While a state is holding a plane, the HUD's settings window shows that
// your mod is controlling it instead of its sliders.
//
// GAME LOADS
//
// Whenever a save loads (or a new game starts), the HUD switches every state
// off and returns every plane to the player's settings, at once, before any
// plugin hears that the load has finished. So after a load, only send what
// differs from that: if the visor is down in the loaded save, switch the
// state on (with kAnimNone, so it applies at once). If it's up, send
// nothing. Registrations are kept.
//
// CUSTOM METERS
//
// Send a MeterUpdate (kSetMeter) to set a bar's value, and whether it's
// flashing or visible; scripts can do the same with the Papyrus functions in
// HeadLockedHUD.psc. Meters are hidden again on every load until set.
//
// Dispatch returns false if the HUD plugin isn't loaded, which is safe to
// ignore. Messages are handled immediately; the data is copied, so it can
// live on your stack.

#include <cstdint>

namespace HMDHUD
{
	inline constexpr const char*   kPluginName = "SkyrimVR-HMD_HUD";
	inline constexpr std::uint32_t kInterfaceVersion = 1;

	enum MessageType : std::uint32_t
	{
		kRegisterState = 0x48484301,  // data: RegisterState
		kSetState = 0x48484302,       // data: SetState
		kSetMeter = 0x48484305,       // data: MeterUpdate
	};

	enum Plane : std::uint32_t
	{
		kMainPlane = 0,
		kSecondPlane = 1,
		kPlaneCount = 2,
	};

	enum Animation : std::uint32_t
	{
		kAnimNone = 0,
		kAnimSlide = 1,
		kAnimFade = 2,
		kAnimFlicker = 3,
	};

	struct RegisterState
	{
		std::uint32_t version = kInterfaceVersion;
		char          id[32]{};        // stable identifier, e.g. "visorDown"
		char          labelOn[64]{};   // what "on" is called, e.g. "Visor down"
		char          labelOff[64]{};  // what "off" is called, e.g. "Visor up"
	};

	struct SetState
	{
		std::uint32_t version = kInterfaceVersion;
		char          id[32]{};
		bool          on = false;
		float         planeDepth[kPlaneCount]{};     // while on: each plane's distance (0: leave it alone)
		float         planeCoverage[kPlaneCount]{};  // while on: each plane's size (0: leave it alone)
		std::uint32_t animation = kAnimNone;         // how planes move (switching on or off)
		float         durationSeconds = 0.0f;        // for slide and fade
	};

	// Sets a custom meter, drawn by the HUD element "@meter:<id>" (added to
	// the HUD automatically the first time; players place and style it in
	// the settings window, or a config file can give it a default look).
	// The same as the Papyrus functions in HeadLockedHUD.psc.
	struct MeterUpdate
	{
		std::uint32_t version = kInterfaceVersion;
		char          id[32]{};     // your meter's id, e.g. "vampireStage"
		char          label[64]{};  // its name in the settings window (empty: leave as it is)
		float         value = -1.0f;  // 0 = empty, 1 = full (below 0: leave as it is)
		bool          flashing = false;
		bool          visible = true;
	};
}