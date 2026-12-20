#pragma once

#include <windows.h>
#include <stdint.h>
#include <d3d9.h>

namespace AGEOverdrive
{
	struct Config
	{
		bool EnableEnginePatches = true;
		int  TargetFPS = 120;
		bool ForceHardwareVertexProcessing = true;
		bool ForceFlipDiscardWindowed = true;
		bool ForceVSync = false;
		bool EnableStateCache = true;
		bool EnableDynamicVBUpgrade = true;
		bool DisableRegionBorders = true;
		bool EnableHoverHitTestCache = true;
		int  HoverThrottleMs = 25;
		int  StationaryHoverRefreshMs = 250;
		bool AutoScaleScrollSpeed = true;
		bool EnableHighResTimer = true;
		bool PinToFirstCCD = true;
		uint32_t AffinityMask = 0x0555; // 6 physical cores on Ryzen CCD0 (logical 0,2,4,6,8,10)
		bool Force120DPIFonts = true;
		float FontScale = 1.20f;
		bool LogPerformanceStats = true;
	};

	struct FrameStats
	{
		uint64_t DrawCalls = 0;
		uint64_t Primitives = 0;
		uint64_t StateCallsTotal = 0;
		uint64_t StateCallsFiltered = 0;
		uint64_t VBLocksDiscard = 0;
		uint64_t HoverCallsTotal = 0;
		uint64_t HoverCallsCached = 0;
	};

	extern Config g_Config;
	extern FrameStats g_Stats;

	void Initialize(HMODULE hSelf);
	void Shutdown();
	void Logf(const char* fmt, ...);

	void TuneCreateDevice(UINT Adapter, D3DDEVTYPE& DeviceType, DWORD& BehaviorFlags, D3DPRESENT_PARAMETERS& PresentParams, IDirect3D9* d3d9);
	void TunePresentParamsOnReset(D3DPRESENT_PARAMETERS& PresentParams);
	void OnPresent();
}
