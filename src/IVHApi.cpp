// Compiles ImGui VR Helper's client handshake stub (LGPL-3.0) into this plugin.
// The stub expects SKSE and Direct3D to be included already, which the
// helper's own build gets from its precompiled header. This wrapper provides
// them so the vendored API files can stay untouched.

#include <SKSE/SKSE.h>

#ifndef NOMINMAX
#	define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#	define WIN32_LEAN_AND_MEAN
#endif
#include <d3d11.h>

#include "../extern/imgui-vr-helper/api/ImGuiVRHelperAPI.cpp"
