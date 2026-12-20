#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "age_overdrive.hpp"
#include <mmsystem.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <algorithm>
#include <vector>
#include <math.h>

#pragma comment(lib, "winmm.lib")

namespace AGEOverdrive
{
	Config g_Config;
	FrameStats g_Stats;

	static FILE* g_LogFile = nullptr;
	static CRITICAL_SECTION g_LogLock;
	static bool g_Initialized = false;
	static bool g_IsRUSExe = false;
	static bool g_ScrollScaled = false;
	static int32_t g_OrigScrollAmount = 0;
	static int32_t g_OrigScrollIncrease = 0;
	static std::vector<HFONT> g_ScaledFonts;
	static uint32_t g_ScaledFontCount = 0;

	using PFN_D3DXCreateFont = HRESULT(WINAPI*)(void* pDevice, HFONT hFont, void** ppFont);

	static HRESULT WINAPI Hook_D3DXCreateFont(void* pDevice, HFONT hFont, void** ppFont)
	{
		// Original IAT thunk in RUS.exe for D3DX81ab.dll!D3DXCreateFont
		auto origFn = *reinterpret_cast<PFN_D3DXCreateFont*>(0x0094F9A8);
		if (!origFn)
			return E_FAIL;

		HFONT fontToUse = hFont;
		if (hFont && g_Config.FontScale > 0.5f && fabsf(g_Config.FontScale - 1.0f) > 0.01f)
		{
			LOGFONTA lf = {};
			if (GetObjectA(hFont, sizeof(lf), &lf) == sizeof(lf))
			{
				const int origH = lf.lfHeight;
				if (origH != 0)
				{
					int newH = static_cast<int>(roundf(static_cast<float>(origH) * g_Config.FontScale));
					if (newH == 0)
						newH = (origH < 0) ? -1 : 1;
					lf.lfHeight = newH;
					lf.lfWidth = 0; // Let GDI preserve natural aspect ratio
					lf.lfQuality = CLEARTYPE_QUALITY;
					HFONT scaled = CreateFontIndirectA(&lf);
					if (scaled)
					{
						g_ScaledFonts.push_back(scaled);
						g_ScaledFontCount++;
						fontToUse = scaled;
						Logf("[FONT] Scaled '%s' height %d -> %d (x%.2f)", lf.lfFaceName, origH, newH, g_Config.FontScale);
					}
				}
			}
		}

		return origFn(pDevice, fontToUse, ppFont);
	}

	// QPC telemetry
	static LARGE_INTEGER g_QpcFreq = {};
	static LARGE_INTEGER g_LastPresentQpc = {};
	static LARGE_INTEGER g_LastReportQpc = {};
	static uint32_t g_WindowFrames = 0;
	static double g_MaxFrameMs = 0.0;
	static double g_FrameTimesSample[2048];
	static uint32_t g_FrameTimesCount = 0;

	// Hover hit-test cache state (only accessed on main Delphi VCL thread)
	struct HoverCacheState
	{
		bool     valid = false;
		void*    lastSelf = nullptr;
		uintptr_t lastRenderCtx = 0;
		void*    lastOutStrVal = nullptr;
		int32_t  lastMouseX = -999999;
		int32_t  lastMouseY = -999999;
		int32_t  lastCamX = -999999;
		int32_t  lastCamY = -999999;
		int32_t  lastZoom = -999999;
		int32_t  lastThingCount = -1;
		DWORD    lastEvalTick = 0;
		int32_t  lastUID = -1;
	} static g_HoverCache;

	void Logf(const char* fmt, ...)
	{
		if (!g_LogFile)
			return;
		EnterCriticalSection(&g_LogLock);
		SYSTEMTIME st;
		GetLocalTime(&st);
		fprintf(g_LogFile, "[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
		va_list args;
		va_start(args, fmt);
		vfprintf(g_LogFile, fmt, args);
		va_end(args);
		fprintf(g_LogFile, "\n");
		fflush(g_LogFile);
		LeaveCriticalSection(&g_LogLock);
	}

	static bool WriteMemoryChecked(uintptr_t addr, const void* expected, const void* patch, size_t len, const char* label)
	{
		__try
		{
			if (expected != nullptr && memcmp(reinterpret_cast<const void*>(addr), expected, len) != 0)
			{
				Logf("[SKIP] Patch '%s' @ 0x%08X: signature mismatch.", label, (unsigned)addr);
				return false;
			}
			DWORD oldProt = 0;
			if (!VirtualProtect(reinterpret_cast<void*>(addr), len, PAGE_EXECUTE_READWRITE, &oldProt))
			{
				Logf("[FAIL] Patch '%s' @ 0x%08X: VirtualProtect failed (%lu).", label, (unsigned)addr, GetLastError());
				return false;
			}
			memcpy(reinterpret_cast<void*>(addr), patch, len);
			DWORD dummy = 0;
			VirtualProtect(reinterpret_cast<void*>(addr), len, oldProt, &dummy);
			FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<const void*>(addr), len);
			Logf("[OK]   Patch '%s' @ 0x%08X (%u bytes applied).", label, (unsigned)addr, (unsigned)len);
			return true;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			Logf("[EXC]  Patch '%s' @ 0x%08X raised exception.", label, (unsigned)addr);
			return false;
		}
	}

	// Call original Delphi `register` method TRenderer.GetThingUIDAtPos @ 0x005CC39C
	static int32_t CallOriginalGetThingUIDAtPos(
		void* self, int32_t mouseX, int32_t mouseY,
		int32_t arg1_ebp8, int32_t arg2_ebpC, void* arg3_outStr_ebp10)
	{
		constexpr uintptr_t kOrigFn = 0x005CC39C;
		int32_t uid = -1;
		__asm
		{
			push arg3_outStr_ebp10
			push arg2_ebpC
			push arg1_ebp8
			mov ecx, mouseY
			mov edx, mouseX
			mov eax, self
			call kOrigFn
			mov uid, eax
		}
		return uid;
	}

	extern "C" int32_t __stdcall HoverHitTestDispatch(
		void* self, int32_t mouseX, int32_t mouseY,
		int32_t arg1_ebp8, int32_t arg2_ebpC, void* arg3_outStr_ebp10)
	{
		g_Stats.HoverCallsTotal++;

		if (!g_Config.EnableHoverHitTestCache || !self || !arg3_outStr_ebp10)
		{
			return CallOriginalGetThingUIDAtPos(self, mouseX, mouseY, arg1_ebp8, arg2_ebpC, arg3_outStr_ebp10);
		}

		uintptr_t renderCtx = 0;
		int32_t zoom = 0, camX = 0, camY = 0, thingCount = 0;
		void* curOutStrVal = nullptr;
		bool readOk = false;

		__try
		{
			auto base = reinterpret_cast<uintptr_t>(self);
			renderCtx = *reinterpret_cast<uintptr_t*>(base + 0x17C);
			uintptr_t thingList = *reinterpret_cast<uintptr_t*>(base + 0x174);
			if (renderCtx != 0)
			{
				zoom = *reinterpret_cast<int32_t*>(renderCtx + 0x30);
				camX = *reinterpret_cast<int32_t*>(renderCtx + 0x34);
				camY = *reinterpret_cast<int32_t*>(renderCtx + 0x38);
				thingCount = thingList ? *reinterpret_cast<int32_t*>(thingList + 0x08) : 0;
				curOutStrVal = *reinterpret_cast<void**>(arg3_outStr_ebp10);
				readOk = true;
			}
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			readOk = false;
		}

		const DWORD now = timeGetTime();

		if (readOk && g_HoverCache.valid &&
			self == g_HoverCache.lastSelf &&
			renderCtx == g_HoverCache.lastRenderCtx &&
			curOutStrVal == g_HoverCache.lastOutStrVal)
		{
			const DWORD elapsed = now - g_HoverCache.lastEvalTick;
			const bool stationary =
				(mouseX == g_HoverCache.lastMouseX) &&
				(mouseY == g_HoverCache.lastMouseY) &&
				(camX == g_HoverCache.lastCamX) &&
				(camY == g_HoverCache.lastCamY) &&
				(zoom == g_HoverCache.lastZoom) &&
				(thingCount == g_HoverCache.lastThingCount);

			if (stationary && elapsed < static_cast<DWORD>(g_Config.StationaryHoverRefreshMs))
			{
				g_Stats.HoverCallsCached++;
				return g_HoverCache.lastUID;
			}

			if (!stationary && elapsed < static_cast<DWORD>(g_Config.HoverThrottleMs))
			{
				g_Stats.HoverCallsCached++;
				return g_HoverCache.lastUID;
			}
		}

		const int32_t uid = CallOriginalGetThingUIDAtPos(self, mouseX, mouseY, arg1_ebp8, arg2_ebpC, arg3_outStr_ebp10);

		if (readOk)
		{
			__try
			{
				g_HoverCache.valid = true;
				g_HoverCache.lastSelf = self;
				g_HoverCache.lastRenderCtx = renderCtx;
				g_HoverCache.lastOutStrVal = *reinterpret_cast<void**>(arg3_outStr_ebp10);
				g_HoverCache.lastMouseX = mouseX;
				g_HoverCache.lastMouseY = mouseY;
				g_HoverCache.lastCamX = camX;
				g_HoverCache.lastCamY = camY;
				g_HoverCache.lastZoom = zoom;
				g_HoverCache.lastThingCount = thingCount;
				g_HoverCache.lastEvalTick = now;
				g_HoverCache.lastUID = uid;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				g_HoverCache.valid = false;
			}
		}

		return uid;
	}

	extern "C" __declspec(naked) void Hook_GetThingUIDAtPos_Thunk()
	{
		__asm
		{
			push dword ptr [esp + 12]
			push dword ptr [esp + 12]
			push dword ptr [esp + 12]
			push ecx
			push edx
			push eax
			call HoverHitTestDispatch
			ret 0x0C
		}
	}

	static void LoadConfig(const char* iniPath)
	{
		g_Config.EnableEnginePatches = GetPrivateProfileIntA("Engine", "EnableEnginePatches", 1, iniPath) != 0;
		g_Config.TargetFPS = GetPrivateProfileIntA("Engine", "TargetFPS", 120, iniPath);
		if (g_Config.TargetFPS < 30) g_Config.TargetFPS = 30;
		if (g_Config.TargetFPS > 300) g_Config.TargetFPS = 300;

		g_Config.DisableRegionBorders = GetPrivateProfileIntA("Engine", "DisableRegionBorders", 1, iniPath) != 0;
		g_Config.AutoScaleScrollSpeed = GetPrivateProfileIntA("Engine", "AutoScaleScrollSpeed", 1, iniPath) != 0;
		g_Config.EnableHoverHitTestCache = GetPrivateProfileIntA("Engine", "EnableHoverHitTestCache", 1, iniPath) != 0;
		g_Config.HoverThrottleMs = GetPrivateProfileIntA("Engine", "HoverThrottleMs", 25, iniPath);
		g_Config.StationaryHoverRefreshMs = GetPrivateProfileIntA("Engine", "StationaryHoverRefreshMs", 250, iniPath);

		g_Config.ForceHardwareVertexProcessing = GetPrivateProfileIntA("Direct3D9", "ForceHardwareVertexProcessing", 1, iniPath) != 0;
		g_Config.ForceFlipDiscardWindowed = GetPrivateProfileIntA("Direct3D9", "ForceFlipDiscardWindowed", 1, iniPath) != 0;
		g_Config.ForceVSync = GetPrivateProfileIntA("Direct3D9", "ForceVSync", 0, iniPath) != 0;
		g_Config.EnableStateCache = GetPrivateProfileIntA("Direct3D9", "EnableStateCache", 1, iniPath) != 0;
		g_Config.EnableDynamicVBUpgrade = GetPrivateProfileIntA("Direct3D9", "EnableDynamicVBUpgrade", 1, iniPath) != 0;

		g_Config.EnableHighResTimer = GetPrivateProfileIntA("System", "EnableHighResTimer", 1, iniPath) != 0;
		g_Config.PinToFirstCCD = GetPrivateProfileIntA("System", "PinToFirstCCD", 1, iniPath) != 0;

		g_Config.Force120DPIFonts = GetPrivateProfileIntA("UI", "Force120DPIFonts", 1, iniPath) != 0;
		char fontScaleBuf[32] = {};
		GetPrivateProfileStringA("UI", "FontScale", "1.20", fontScaleBuf, sizeof(fontScaleBuf), iniPath);
		float fs = static_cast<float>(atof(fontScaleBuf));
		if (fs >= 0.75f && fs <= 2.50f)
			g_Config.FontScale = fs;

		char maskBuf[32] = {};
		GetPrivateProfileStringA("System", "AffinityMaskHex", "0x0555", maskBuf, sizeof(maskBuf), iniPath);
		uint32_t parsedMask = strtoul(maskBuf, nullptr, 0);
		if (parsedMask != 0)
			g_Config.AffinityMask = parsedMask;

		g_Config.LogPerformanceStats = GetPrivateProfileIntA("Diagnostics", "LogPerformanceStats", 1, iniPath) != 0;
	}

	static void ApplySystemOptimizations()
	{
		if (g_Config.EnableHighResTimer)
		{
			timeBeginPeriod(1);
			HMODULE ntdll = GetModuleHandleA("ntdll.dll");
			if (ntdll)
			{
				using PFN_NtSetTimerResolution = LONG(NTAPI*)(ULONG, BOOLEAN, PULONG);
				auto fn = reinterpret_cast<PFN_NtSetTimerResolution>(GetProcAddress(ntdll, "NtSetTimerResolution"));
				if (fn)
				{
					ULONG actual = 0;
					fn(5000, TRUE, &actual); // 0.5 ms timer resolution
					Logf("[SYS]  High-resolution kernel timer active (actual = %lu * 100ns).", actual);
				}
			}
		}

		if (g_Config.PinToFirstCCD)
		{
			DWORD_PTR procMask = 0, sysMask = 0;
			if (GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask))
			{
				DWORD_PTR desired = static_cast<DWORD_PTR>(g_Config.AffinityMask) & sysMask;
				if (desired != 0)
				{
					SetProcessAffinityMask(GetCurrentProcess(), desired);
					Logf("[SYS]  Process CPU affinity pinned to CCD0 mask 0x%04X (system mask 0x%08X).",
						(unsigned)desired, (unsigned)sysMask);
				}
			}
			SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
		}
	}

	static void ApplyRUSMemoryPatches()
	{
		if (!g_Config.EnableEnginePatches)
			return;

		// 1. Unlock hardcoded 25 FPS engine cap at VA 0x0092BDD0 (Int64 = 25) and TRenderer.Create init at VA 0x005CAC5A (Int32 = 25)
		const int64_t expectedFps25 = 25;
		const int64_t newTargetFps = static_cast<int64_t>(g_Config.TargetFPS);
		WriteMemoryChecked(0x0092BDD0, &expectedFps25, &newTargetFps, sizeof(int64_t), "Unlock NormalTargetFPS (25 -> TargetFPS)");

		const int32_t expectedInit25 = 25;
		const int32_t newInitFps = g_Config.TargetFPS;
		WriteMemoryChecked(0x005CAC5A, &expectedInit25, &newInitFps, sizeof(int32_t), "Unlock TRenderer.Create initial TargetFPS (25 -> TargetFPS)");

		// 2. Raise HostingTargetFPS at VA 0x0092BDDC (Int32 = 100) if TargetFPS > 100
		if (g_Config.TargetFPS > 100)
		{
			const int32_t expectedHost100 = 100;
			const int32_t newHostFps = g_Config.TargetFPS;
			WriteMemoryChecked(0x0092BDDC, &expectedHost100, &newHostFps, sizeof(int32_t), "Raise HostingTargetFPS");
		}

		// 3. Bypass TOmegaTimer.AppOnIdle MaxFPS=100 DFM ceiling so QPC TargetFPS paces cleanly (VA 0x004CA48A: 74 1E -> EB 1E)
		const uint8_t expectedJz[2] = { 0x74, 0x1E };
		const uint8_t patchJmp[2]   = { 0xEB, 0x1E };
		WriteMemoryChecked(0x004CA48A, expectedJz, patchJmp, 2, "Bypass DFM MaxFPS=100 ceiling in TOmegaTimer.AppOnIdle");

		// 4. Scale 2-second blink/watchdog frame dividers (50 frames @ 25 FPS -> 2 * TargetFPS)
		const int32_t scaledDivInt = g_Config.TargetFPS * 2;
		const float   scaledDivFlt = static_cast<float>(scaledDivInt);
		const int32_t origDiv50Int = 50;
		const float   origDiv50Flt = 50.0f;

		// TMain divider: VA 0x005215FA (after `bb` = mov ebx, 50) & float at VA 0x00521728
		WriteMemoryChecked(0x005215FA, &origDiv50Int, &scaledDivInt, 4, "Scale TMain 2s frame divider (int)");
		WriteMemoryChecked(0x00521728, &origDiv50Flt, &scaledDivFlt, 4, "Scale TMain 2s frame divider (float)");

		// TRenderer blink divider: VA 0x005CB33F (after `b9` = mov ecx, 50) & float at VA 0x005CC1A4
		WriteMemoryChecked(0x005CB33F, &origDiv50Int, &scaledDivInt, 4, "Scale TRenderer blink divider (int)");
		WriteMemoryChecked(0x005CC1A4, &origDiv50Flt, &scaledDivFlt, 4, "Scale TRenderer blink divider (float)");

		// 5. Patch TOmegaScreen CreateDevice HAL flags in binary (0x20 -> 0x40) as belt-and-suspenders
		if (g_Config.ForceHardwareVertexProcessing)
		{
			const uint8_t expectedSwVp[5] = { 0xBE, 0x20, 0x00, 0x00, 0x00 };
			const uint8_t patchHwVp[5]    = { 0xBE, 0x40, 0x00, 0x00, 0x00 };
			WriteMemoryChecked(0x004C56FD, expectedSwVp, patchHwVp, 5, "TOmegaScreen HAL VP1 -> Hardware VP");
			WriteMemoryChecked(0x004C570B, expectedSwVp, patchHwVp, 5, "TOmegaScreen HAL VP2 -> Hardware VP");
		}

		// 6. Disable default RegionsBorders=1 in DATA (VA 0x0092A910)
		if (g_Config.DisableRegionBorders)
		{
			const uint8_t expectedRb1 = 0x01;
			const uint8_t patchRb0    = 0x00;
			WriteMemoryChecked(0x0092A910, &expectedRb1, &patchRb0, 1, "Default RegionsBorders -> 0");
		}

		// 7. Hook per-frame TRenderer.GetThingUIDAtPos call inside TRenderer.Render @ VA 0x005CAEE7
		if (g_Config.EnableHoverHitTestCache)
		{
			const uint8_t expectedCall[5] = { 0xE8, 0xB0, 0x14, 0x00, 0x00 };
			uint8_t patchCall[5] = { 0xE8, 0, 0, 0, 0 };
			const uintptr_t hookAddr = reinterpret_cast<uintptr_t>(&Hook_GetThingUIDAtPos_Thunk);
			const int32_t rel32 = static_cast<int32_t>(hookAddr - (0x005CAEE7 + 5));
			memcpy(&patchCall[1], &rel32, sizeof(int32_t));
			WriteMemoryChecked(0x005CAEE7, expectedCall, patchCall, 5, "Hook per-frame TRenderer.GetThingUIDAtPos (Hover Cache)");
		}

		// 8. Force built-in 120 DPI font mode (g_fntUse120DPI default @ VA 0x009296C4)
		if (g_Config.Force120DPIFonts)
		{
			const uint8_t expected0 = 0x00;
			const uint8_t patch1 = 0x01;
			WriteMemoryChecked(0x009296C4, &expected0, &patch1, 1, "Default fntUse120DPI -> 1");
		}

		// 9. Hook D3DXCreateFont call site @ VA 0x004C49D7 for global font scaling + ClearType
		if (fabsf(g_Config.FontScale - 1.0f) > 0.01f)
		{
			const uint8_t expectedFontCall[5] = { 0xE8, 0x80, 0xD8, 0xFE, 0xFF };
			uint8_t patchFontCall[5] = { 0xE8, 0, 0, 0, 0 };
			const uintptr_t hookAddr = reinterpret_cast<uintptr_t>(&Hook_D3DXCreateFont);
			const int32_t rel32 = static_cast<int32_t>(hookAddr - (0x004C49D7 + 5));
			memcpy(&patchFontCall[1], &rel32, sizeof(int32_t));
			WriteMemoryChecked(0x004C49D7, expectedFontCall, patchFontCall, 5, "Hook D3DXCreateFont (1080p Font Scale + ClearType)");
		}
	}

	void Initialize(HMODULE /*hSelf*/)
	{
		if (g_Initialized)
			return;
		g_Initialized = true;

		InitializeCriticalSection(&g_LogLock);
		QueryPerformanceFrequency(&g_QpcFreq);

		char exePath[MAX_PATH] = {};
		GetModuleFileNameA(nullptr, exePath, MAX_PATH);
		const char* exeSlash = strrchr(exePath, '\\');
		const char* exeName = exeSlash ? (exeSlash + 1) : exePath;

		char dirPath[MAX_PATH] = {};
		strncpy_s(dirPath, exePath, _TRUNCATE);
		char* lastSlash = strrchr(dirPath, '\\');
		if (lastSlash)
			*(lastSlash + 1) = '\0';

		char iniPath[MAX_PATH] = {};
		snprintf(iniPath, sizeof(iniPath), "%sRUS_EngineMod.ini", dirPath);
		LoadConfig(iniPath);

		if (g_Config.LogPerformanceStats)
		{
			char logPath[MAX_PATH] = {};
			snprintf(logPath, sizeof(logPath), "%sRUS_EngineMod.log", dirPath);
			fopen_s(&g_LogFile, logPath, "w");
		}

		Logf("=== AGE-Overdrive Engine Mod v1.1 Initialized ===");
		Logf("Host executable: %s", exePath);
		Logf("Config: TargetFPS=%d, HwVP=%d, FlipDiscard=%d, StateCache=%d, DynVB=%d, NoBorders=%d, HoverCache=%d (%dms/%dms), 120DPI=%d, FontScale=%.2f",
			g_Config.TargetFPS,
			(int)g_Config.ForceHardwareVertexProcessing,
			(int)g_Config.ForceFlipDiscardWindowed,
			(int)g_Config.EnableStateCache,
			(int)g_Config.EnableDynamicVBUpgrade,
			(int)g_Config.DisableRegionBorders,
			(int)g_Config.EnableHoverHitTestCache,
			g_Config.HoverThrottleMs,
			g_Config.StationaryHoverRefreshMs,
			(int)g_Config.Force120DPIFonts,
			g_Config.FontScale);

		g_IsRUSExe = (_stricmp(exeName, "RUS.exe") == 0);
		if (g_IsRUSExe)
		{
			ApplySystemOptimizations();
			ApplyRUSMemoryPatches();
		}
		else
		{
			Logf("[INFO] Non-RUS executable detected ('%s'); skipping RUS.exe memory patches.", exeName);
		}
	}

	void Shutdown()
	{
		if (!g_Initialized)
			return;
		Logf("=== AGE-Overdrive Shutdown ===");
		for (HFONT hf : g_ScaledFonts)
		{
			if (hf) DeleteObject(hf);
		}
		g_ScaledFonts.clear();
		if (g_Config.EnableHighResTimer && g_IsRUSExe)
			timeEndPeriod(1);
		if (g_LogFile)
		{
			fclose(g_LogFile);
			g_LogFile = nullptr;
		}
		DeleteCriticalSection(&g_LogLock);
		g_Initialized = false;
	}

	void TuneCreateDevice(UINT Adapter, D3DDEVTYPE& DeviceType, DWORD& BehaviorFlags, D3DPRESENT_PARAMETERS& PresentParams, IDirect3D9* d3d9)
	{
		if (d3d9)
		{
			D3DADAPTER_IDENTIFIER9 id = {};
			if (SUCCEEDED(d3d9->GetAdapterIdentifier(Adapter, 0, &id)))
			{
				Logf("[D3D9] Adapter %u: %s (Driver: %s)", Adapter, id.Description, id.Driver);
			}
		}

		// Preserve Delphi x87 extended-precision FPU control word!
		BehaviorFlags |= D3DCREATE_FPU_PRESERVE;

		if (g_Config.ForceHardwareVertexProcessing && DeviceType == D3DDEVTYPE_HAL)
		{
			BehaviorFlags &= ~(D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_MIXED_VERTEXPROCESSING);
			BehaviorFlags |= D3DCREATE_HARDWARE_VERTEXPROCESSING;
		}

		TunePresentParamsOnReset(PresentParams);

		Logf("[D3D9] CreateDevice: %ux%u, Windowed=%d, SwapEffect=%d, BackBuffers=%u, Interval=0x%X, BehaviorFlags=0x%X",
			PresentParams.BackBufferWidth,
			PresentParams.BackBufferHeight,
			PresentParams.Windowed,
			(int)PresentParams.SwapEffect,
			PresentParams.BackBufferCount,
			(unsigned)PresentParams.PresentationInterval,
			(unsigned)BehaviorFlags);
	}

	void TunePresentParamsOnReset(D3DPRESENT_PARAMETERS& PresentParams)
	{
		if (g_Config.ForceFlipDiscardWindowed && PresentParams.Windowed)
		{
			if ((PresentParams.Flags & D3DPRESENTFLAG_LOCKABLE_BACKBUFFER) == 0)
			{
				PresentParams.SwapEffect = D3DSWAPEFFECT_DISCARD;
				if (PresentParams.BackBufferCount < 2)
					PresentParams.BackBufferCount = 2;
			}
		}

		PresentParams.PresentationInterval = g_Config.ForceVSync
			? D3DPRESENT_INTERVAL_ONE
			: D3DPRESENT_INTERVAL_IMMEDIATE;
	}

	static void TryAutoScaleScrollSpeedOnce()
	{
		if (g_ScrollScaled || !g_IsRUSExe || !g_Config.AutoScaleScrollSpeed || !g_Config.EnableEnginePatches)
			return;

		__try
		{
			// Ensure RegionsBorders stays 0 even after General.opt finishes loading
			if (g_Config.DisableRegionBorders)
			{
				uint8_t* pRb = *reinterpret_cast<uint8_t**>(0x009384EC);
				if (pRb) *pRb = 0;
			}

			int32_t* pScrollAmount   = *reinterpret_cast<int32_t**>(0x00938BFC);
			int32_t* pScrollIncrease = *reinterpret_cast<int32_t**>(0x00938D38);
			if (pScrollAmount && pScrollIncrease && *pScrollAmount > 0)
			{
				g_OrigScrollAmount = *pScrollAmount;
				g_OrigScrollIncrease = *pScrollIncrease;

				if (g_Config.TargetFPS > 25 && g_OrigScrollAmount >= 100)
				{
					int32_t scaledAmt = static_cast<int32_t>((g_OrigScrollAmount * 25.0 / g_Config.TargetFPS) + 0.5);
					int32_t scaledInc = static_cast<int32_t>((g_OrigScrollIncrease * 25.0 / g_Config.TargetFPS) + 0.5);
					if (scaledAmt < 10) scaledAmt = 10;
					if (scaledInc < 1)  scaledInc = 1;

					*pScrollAmount = scaledAmt;
					*pScrollIncrease = scaledInc;
					Logf("[ENG]  Auto-scaled edge-scroll step for %d FPS: ScrollAmount %d -> %d, ScrollIncrease %d -> %d",
						g_Config.TargetFPS, g_OrigScrollAmount, scaledAmt, g_OrigScrollIncrease, scaledInc);
				}
				g_ScrollScaled = true;
			}
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			g_ScrollScaled = true;
		}
	}

	void OnPresent()
	{
		TryAutoScaleScrollSpeedOnce();

		if (!g_Config.LogPerformanceStats || !g_LogFile)
			return;

		LARGE_INTEGER now;
		QueryPerformanceCounter(&now);

		if (g_LastPresentQpc.QuadPart != 0)
		{
			const double frameMs = (now.QuadPart - g_LastPresentQpc.QuadPart) * 1000.0 / g_QpcFreq.QuadPart;
			g_WindowFrames++;
			if (frameMs > g_MaxFrameMs)
				g_MaxFrameMs = frameMs;
			if (g_FrameTimesCount < _countof(g_FrameTimesSample))
				g_FrameTimesSample[g_FrameTimesCount++] = frameMs;

			const double sinceReportSec = static_cast<double>(now.QuadPart - g_LastReportQpc.QuadPart) / g_QpcFreq.QuadPart;
			if (sinceReportSec >= 5.0 && g_WindowFrames > 0)
			{
				const double avgFps = g_WindowFrames / sinceReportSec;
				double low1PctFps = avgFps;
				if (g_FrameTimesCount >= 10)
				{
					std::sort(g_FrameTimesSample, g_FrameTimesSample + g_FrameTimesCount);
					size_t idx99 = (g_FrameTimesCount * 99) / 100;
					if (idx99 >= g_FrameTimesCount) idx99 = g_FrameTimesCount - 1;
					if (g_FrameTimesSample[idx99] > 0.001)
						low1PctFps = 1000.0 / g_FrameTimesSample[idx99];
				}

				const double stateHitPct = g_Stats.StateCallsTotal
					? (100.0 * g_Stats.StateCallsFiltered / g_Stats.StateCallsTotal) : 0.0;
				const double hoverHitPct = g_Stats.HoverCallsTotal
					? (100.0 * g_Stats.HoverCallsCached / g_Stats.HoverCallsTotal) : 0.0;

				Logf("[PERF] Avg FPS: %.1f | 1%% Low: %.1f FPS (MaxFrame: %.2f ms) | Draws/f: %llu | StateFilter: %.1f%% (%llu/%llu) | HoverCache: %.1f%% (%llu/%llu)",
					avgFps,
					low1PctFps,
					g_MaxFrameMs,
					g_Stats.DrawCalls / g_WindowFrames,
					stateHitPct, g_Stats.StateCallsFiltered, g_Stats.StateCallsTotal,
					hoverHitPct, g_Stats.HoverCallsCached, g_Stats.HoverCallsTotal);

				g_LastReportQpc = now;
				g_WindowFrames = 0;
				g_MaxFrameMs = 0.0;
				g_FrameTimesCount = 0;
				g_Stats = FrameStats{};
			}
		}
		else
		{
			g_LastReportQpc = now;
		}

		g_LastPresentQpc = now;
	}
}
