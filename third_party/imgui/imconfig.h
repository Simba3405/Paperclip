//-----------------------------------------------------------------------------
// Dear ImGui: user configuration
//-----------------------------------------------------------------------------
#pragma once

//---- Define assertion handler. Defaults to calling assert().
//#define IM_ASSERT(_EXPR)  MyAssert(_EXPR)

//---- Define attributes of all API symbols declarations, e.g. for DLL under Windows
//#define IMGUI_API __declspec( dllexport )

//---- Don't define obsolete functions/enums/behaviors.
//#define IMGUI_DISABLE_OBSOLETE_FUNCTIONS

//---- Include imgui_user.h at the end of imgui.h (convenient for user to only explicitly include vanilla imgui.h)
//#define IMGUI_INCLUDE_IMGUI_USER_H

//---- Pack colors to BGRA8 instead of RGBA8 (to avoid converting from one to another)
//#define IMGUI_USE_BGRA_PACKED_COLOR

//---- Use 32-bit indices buffer for ImDrawIdx (default is 16-bit)
//#define ImDrawIdx unsigned int

//---- Use 32-bit for ImWchar (default is 16-bit) to support full unicode code points.
//#define IMGUI_USE_WCHAR32

//---- Avoid multiple KERNEL or USER32 API calls.
//#define IMGUI_DISABLE_WIN32_FUNCTIONS

//---- Enable Win32 clipboard and mouse cursor support (default is 1)
//#define IMGUI_ENABLE_WIN32_DEFAULT_IME_FUNCTIONS
