#include "SDLApplication.h"
#include "SDLWindow.h"
#include "SDLGamepad.h"
#include "SDLJoystick.h"
#include <graphics/RenderThread.h>
#include "../../graphics/opengl/OpenGLBindings.h"
#include <graphics/PerformanceMonitor.h>
#include <system/System.h>
#include <map>
#include <stdint.h>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <thread>

#ifdef HX_MACOS
#include <CoreFoundation/CoreFoundation.h>
#endif

#if defined(HX_WINDOWS) && !defined(HX_WINRT)
#include <windows.h>
#include <timeapi.h>
#include <dwmapi.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#endif

#if defined(_MSC_VER) || defined(__i386__) || defined(__x86_64__) || defined(_M_IX86) || defined(_M_X64)
#include <immintrin.h>
#endif

#if defined(_MSC_VER) || defined(__i386__) || defined(__x86_64__) || defined(_M_IX86) || defined(_M_X64)
#define LIME_PAUSE() _mm_pause()
#elif defined(__arm__) || defined(__aarch64__) || defined(_M_ARM) || defined(_M_ARM64)
#define LIME_PAUSE() __asm__ __volatile__ ("yield")
#else
#define LIME_PAUSE()
#endif

#ifdef EMSCRIPTEN
#include "emscripten.h"
#endif


namespace lime {


	AutoGCRoot* Application::callback = 0;
	SDLApplication* SDLApplication::currentApplication = 0;

	const int analogAxisDeadZone = 1000;
	static std::map<int, std::map<int, int>> gamepadsAxisMap;
	static double accumulator = 0.0;
	static double accumulatorRender = 0.0;
	bool inBackground = false;
	static uint64_t perfFreq = 0;
	static uint64_t lastPerfCounter = 0;
	static uint64_t nextPerfCounter = 0;
	static uint64_t periodPerfTicks = 0;
	static uint64_t lastRenderPerfCounter = 0;
	static uint64_t nextRenderPerfCounter = 0;
	static uint64_t periodRenderPerfTicks = 0;
	static bool hrInit = false;
	#if defined(HX_WINDOWS) && !defined(HX_WINRT)
	static bool dwmForceRefresh = true;
	#endif

	static inline void MarkDwmRefresh () {
		#if defined(HX_WINDOWS) && !defined(HX_WINRT)
		dwmForceRefresh = true;
		#endif
	}

	static inline uint64_t MsToPerfTicks (double ms, uint64_t frequency) {
		if (frequency == 0 || ms <= 0.0) return 1;
		long long ticks = std::llround (ms * static_cast<double> (frequency) / 1000.0);
		return ticks > 0 ? static_cast<uint64_t> (ticks) : 1ULL;
	}

	#if defined(HX_WINDOWS) && !defined(HX_WINRT)
	typedef HRESULT (WINAPI *PFN_DwmGetCompositionTimingInfo) (HWND, DWM_TIMING_INFO*);
	typedef HANDLE (WINAPI *PFN_AvSetMmThreadCharacteristicsW) (LPCWSTR, LPDWORD);

	static bool IsDwmPacingEnabled () {
		static int cached = -1;
		if (cached < 0) {
			const char* env = std::getenv ("AZURE_DWM_PACE");
			cached = (env != nullptr && env[0] == '0' && env[1] == '\0') ? 0 : 1;
		}
		return cached != 0;
	}

	static void EnableWindowsGameThreadPriority () {
		static bool done = false;
		if (done) return;
		done = true;
		HMODULE hAvrt = GetModuleHandleW (L"avrt.dll");
		if (hAvrt == nullptr) hAvrt = LoadLibraryW (L"avrt.dll");
		if (hAvrt != nullptr) {
			auto pfn = reinterpret_cast<PFN_AvSetMmThreadCharacteristicsW> (
				GetProcAddress (hAvrt, "AvSetMmThreadCharacteristicsW"));
			if (pfn != nullptr) {
				DWORD taskIndex = 0;
				pfn (L"Games", &taskIndex);
			}
		}
	}

	static bool IsDwmPacingEligible (int& outDisplayHz) {
		outDisplayHz = 0;
		if (SDLWindow::windows.empty ()) return false;
		for (SDLWindow* win : SDLWindow::windows) {
			if (win == nullptr || win->sdlWindow == nullptr) continue;
			Uint32 flags = SDL_GetWindowFlags (win->sdlWindow);
			if ((flags & SDL_WINDOW_MINIMIZED) != 0) continue;
			// Skip only true mode-switching exclusive fullscreen (`SDL_WINDOW_FULLSCREEN`
			// without the `_DESKTOP` bit). Borderless desktop fullscreen (`SDL_WINDOW_FULLSCREEN_DESKTOP`,
			// used by F11) runs on the desktop VBlank clock and needs DWM VBlank phase-lock +
			// DwmFlush() to avoid beat-frequency judder and multi-frame queue bursts.
			if ((flags & SDL_WINDOW_FULLSCREEN_DESKTOP) == SDL_WINDOW_FULLSCREEN)
				return false;

			int displayIdx = SDL_GetWindowDisplayIndex (win->sdlWindow);
			if (displayIdx >= 0) {
				SDL_DisplayMode dm;
				if (SDL_GetCurrentDisplayMode (displayIdx, &dm) == 0 && dm.refresh_rate > 0)
					outDisplayHz = dm.refresh_rate;
			}
			return true;
		}
		return false;
	}

	static bool QueryDwmTimingCached (uint64_t nowPerf, uint64_t frequency, bool forceRefresh,
		uint64_t& outQpcVBlank, uint64_t& outQpcPeriod) {
		static PFN_DwmGetCompositionTimingInfo pfnGetTiming = nullptr;
		static bool resolved = false;
		static bool hasCached = false;
		static uint64_t cachedVBlank = 0;
		static uint64_t cachedPeriod = 0;
		static uint64_t lastQueryPerf = 0;

		if (!resolved) {
			resolved = true;
			HMODULE hDwm = GetModuleHandleW (L"dwmapi.dll");
			if (hDwm == nullptr) hDwm = LoadLibraryW (L"dwmapi.dll");
			if (hDwm != nullptr) {
				pfnGetTiming = reinterpret_cast<PFN_DwmGetCompositionTimingInfo> (
					GetProcAddress (hDwm, "DwmGetCompositionTimingInfo"));
			}
		}
		if (pfnGetTiming == nullptr || frequency == 0) return false;

		const uint64_t refreshInterval = frequency / 10; // ~100ms
		if (forceRefresh || !hasCached || nowPerf < lastQueryPerf || (nowPerf - lastQueryPerf) >= refreshInterval) {
			DWM_TIMING_INFO ti;
			ZeroMemory (&ti, sizeof (ti));
			ti.cbSize = sizeof (ti);
			if (SUCCEEDED (pfnGetTiming (nullptr, &ti)) && ti.qpcRefreshPeriod > 0 && ti.qpcVBlank > 0) {
				cachedVBlank = static_cast<uint64_t> (ti.qpcVBlank);
				cachedPeriod = static_cast<uint64_t> (ti.qpcRefreshPeriod);
				lastQueryPerf = nowPerf;
				hasCached = true;
			} else if (forceRefresh) {
				hasCached = false;
				return false;
			}
		}
		if (!hasCached) return false;
		outQpcVBlank = cachedVBlank;
		outQpcPeriod = cachedPeriod;
		return true;
	}

	// Phase-lock render deadlines to DWM's actual hardware VBlank when windowed, maximized,
	// or borderless desktop fullscreen (`SDL_WINDOW_FULLSCREEN_DESKTOP`) and target draw period
	// is within +/-2.5% of 1x or 2x DWM refresh period (matching the active monitor's refresh rate).
	// At 1x native refresh (`outUseDwmFlushSync = true`), pairs with `RenderThread`
	// `effectiveMaxPendingFrames = 1` + `glFlush() -> DwmFlush() -> SDL_GL_SwapWindow()`
	// using a generous 2.0-5.0ms lead window so CPU+GPU variance is 100% absorbed by
	// DwmFlush() while keeping main-thread high-Hz logic updates completely stall-free.
	static bool ComputeNextDwmRenderDeadline (uint64_t nowPerf, uint64_t lastTarget,
		uint64_t targetPeriodTicks, uint64_t frequency, bool forceRefresh,
		uint64_t& outNextDeadline, bool& outUseDwmFlushSync) {
		outUseDwmFlushSync = false;
		if (!IsDwmPacingEnabled () || frequency == 0 || targetPeriodTicks == 0) return false;
		int displayHz = 0;
		if (!IsDwmPacingEligible (displayHz)) return false;

		uint64_t qpcVBlank = 0;
		uint64_t qpcPeriod = 0;
		if (!QueryDwmTimingCached (nowPerf, frequency, forceRefresh, qpcVBlank, qpcPeriod))
			return false;

		// Multi-monitor safety: if the window is on a monitor whose refresh rate differs
		// from DWM's composition clock (e.g. 144Hz secondary + 60Hz primary), do not throttle
		// it to the wrong monitor's DWM VBlank.
		if (displayHz > 0) {
			const double dwmHz = static_cast<double> (frequency) / static_cast<double> (qpcPeriod);
			const double relDiff = std::fabs (dwmHz - static_cast<double> (displayHz)) / static_cast<double> (displayHz);
			if (relDiff > 0.035)
				return false;
		}

		const double ratio = static_cast<double> (targetPeriodTicks) / static_cast<double> (qpcPeriod);
		uint64_t divisor = 0;
		if (ratio >= 0.975 && ratio <= 1.025) {
			divisor = 1;
			outUseDwmFlushSync = true;
		} else if (ratio >= 1.95 && ratio <= 2.05) {
			divisor = 2;
			outUseDwmFlushSync = false;
		} else {
			return false;
		}

		const uint64_t stepTicks = qpcPeriod * divisor;
		uint64_t leadTicks = 0;
		if (outUseDwmFlushSync) {
			const uint64_t minLead = (frequency * 20) / 10000; // 2.0 ms
			const uint64_t maxLead = (frequency * 50) / 10000; // 5.0 ms
			leadTicks = (qpcPeriod * 2) / 5;                   // 40% of refresh
			if (leadTicks < minLead) leadTicks = minLead;
			if (leadTicks > maxLead) leadTicks = maxLead;
			if (leadTicks >= stepTicks / 2) leadTicks = (stepTicks * 2) / 5;
		} else {
			const uint64_t minLead = frequency / 1000;         // 1.0 ms
			const uint64_t maxLead = (frequency * 25) / 10000; // 2.5 ms
			leadTicks = qpcPeriod / 5;                         // 20% of refresh
			if (leadTicks < minLead) leadTicks = minLead;
			if (leadTicks > maxLead) leadTicks = maxLead;
			if (leadTicks >= stepTicks / 2) leadTicks = stepTicks / 4;
		}

		const uint64_t minFromNow = nowPerf + (stepTicks / 3);
		const uint64_t minFromLast = (lastTarget > 0) ? (lastTarget + (stepTicks / 2)) : minFromNow;
		const uint64_t floorTarget = (minFromLast > minFromNow) ? minFromLast : minFromNow;

		const int64_t sAnchor = static_cast<int64_t> (qpcVBlank) - static_cast<int64_t> (leadTicks);
		const int64_t sFloor = static_cast<int64_t> (floorTarget);
		const int64_t sStep = static_cast<int64_t> (stepTicks);

		int64_t diff = sFloor - sAnchor;
		int64_t k = 0;
		if (diff > 0) {
			k = (diff + sStep - 1) / sStep;
		} else {
			k = -((-diff) / sStep);
			while (sAnchor + k * sStep < sFloor) ++k;
		}

		const int64_t scheduled = sAnchor + k * sStep;
		if (scheduled <= static_cast<int64_t> (nowPerf)) return false;
		outNextDeadline = static_cast<uint64_t> (scheduled);
		return true;
	}
	#endif

	static void SetDwmSyncState (bool active, uint64_t pacedPeriodTicks = 0) {
		RenderThread::dwmWindowedSyncActive.store (active, std::memory_order_release);
		bool lowLatencyQueue = active;
		if (!lowLatencyQueue && perfFreq > 0 && pacedPeriodTicks > 0) {
			// Even when drawFramerate doesn't match 1x DWM Hz (e.g. 120 FPS on 165Hz or
			// mixed-Hz dual monitors), capping in-flight frames to 1 at <= 240 FPS prevents
			// 3-frame RenderThread queue pileups and visible frame-pacing bursts.
			const uint64_t ticks245Hz = perfFreq / 245;
			if (pacedPeriodTicks >= ticks245Hz)
				lowLatencyQueue = true;
		}
		RenderThread::effectiveMaxPendingFrames.store (
			lowLatencyQueue ? 1 : RenderThread::MaxPendingFrames,
			std::memory_order_release);
	}

	static void ScheduleNextRenderDeadline (uint64_t nowPerf, uint64_t prevTarget, bool forceRefresh) {
		if (periodRenderPerfTicks == 0) periodRenderPerfTicks = 1;
		#if defined(HX_WINDOWS) && !defined(HX_WINRT)
		uint64_t dwmDeadline = 0;
		bool useDwmFlush = false;
		bool doForce = forceRefresh || dwmForceRefresh;
		if (ComputeNextDwmRenderDeadline (nowPerf, prevTarget, periodRenderPerfTicks, perfFreq, doForce, dwmDeadline, useDwmFlush)) {
			dwmForceRefresh = false;
			SetDwmSyncState (useDwmFlush, periodRenderPerfTicks);
			nextRenderPerfCounter = dwmDeadline;
			return;
		}
		if (doForce) dwmForceRefresh = false;
		SetDwmSyncState (false, periodRenderPerfTicks);
		#else
		(void)forceRefresh;
		#endif
		uint64_t candidate = (prevTarget > 0) ? (prevTarget + periodRenderPerfTicks) : (nowPerf + periodRenderPerfTicks);
		if (candidate <= nowPerf) {
			candidate = nowPerf + periodRenderPerfTicks;
		}
		nextRenderPerfCounter = candidate;
	}

	static void ScheduleNextUpdateDeadline (uint64_t nowPerf, uint64_t prevTarget, bool splitRender) {
		if (periodPerfTicks == 0) periodPerfTicks = 1;
		#if defined(HX_WINDOWS) && !defined(HX_WINRT)
		if (!splitRender) {
			uint64_t dwmDeadline = 0;
			bool useDwmFlush = false;
			bool doForce = dwmForceRefresh;
			if (ComputeNextDwmRenderDeadline (nowPerf, prevTarget, periodPerfTicks, perfFreq, doForce, dwmDeadline, useDwmFlush)) {
				dwmForceRefresh = false;
				SetDwmSyncState (useDwmFlush, periodPerfTicks);
				nextPerfCounter = dwmDeadline;
				return;
			}
			if (doForce) dwmForceRefresh = false;
			SetDwmSyncState (false, periodPerfTicks);
		}
		#else
		(void)splitRender;
		#endif
		uint64_t candidate = (prevTarget > 0) ? (prevTarget + periodPerfTicks) : (nowPerf + periodPerfTicks);
		if (candidate <= nowPerf) {
			candidate = nowPerf + periodPerfTicks;
		}
		nextPerfCounter = candidate;
	}

	static double FrameRateOverride (const char* name, double fallback) {
		const char* value = std::getenv (name);
		if (value == NULL || *value == '\0') return fallback;
		char* end = NULL;
		const double parsed = std::strtod (value, &end);
		return end != value && *end == '\0' && parsed > 0.0
			? parsed : fallback;
	}

	// Sleep against an absolute high-resolution deadline and reserve the
	// final 450 microseconds for a short spin to achieve <0.05 ms wake
	// precision on Windows high-resolution waitable timers without burning
	// a whole core.
	static void WaitForFrameDeadline (uint64_t deadline, uint64_t frequency) {
		if (frequency == 0) return;
		uint64_t now = SDL_GetPerformanceCounter ();
		if (now >= deadline) return;

		const uint64_t spinReserve = (frequency * 45) / 100000; // 450 us for <0.05ms wake precision
		const uint64_t remaining = deadline - now;
		if (remaining > spinReserve) {
			const uint64_t waitTicks = remaining - spinReserve;
			#if defined(HX_WINDOWS) && !defined(HX_WINRT)
			struct HighResolutionTimer {
				HANDLE handle;
				HighResolutionTimer () : handle (CreateWaitableTimerExW (
					NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
					TIMER_MODIFY_STATE | SYNCHRONIZE)) {
					if (handle == NULL)
						handle = CreateWaitableTimerW (NULL, FALSE, NULL);
				}
				~HighResolutionTimer () {
					if (handle != NULL) CloseHandle (handle);
				}
			};
			static thread_local HighResolutionTimer timer;
			if (timer.handle != NULL) {
				const uint64_t wait100ns = waitTicks * 10000000ULL / frequency;
				if (wait100ns > 0) {
					LARGE_INTEGER dueTime;
					dueTime.QuadPart = -static_cast<LONGLONG> (wait100ns);
					if (SetWaitableTimer (timer.handle, &dueTime, 0, NULL,
						NULL, FALSE))
						WaitForSingleObject (timer.handle, INFINITE);
				}
			} else {
				std::this_thread::yield ();
			}
			#else
			const uint64_t waitMicros = waitTicks * 1000000ULL / frequency;
			if (waitMicros > 0)
				std::this_thread::sleep_for (
					std::chrono::microseconds (waitMicros));
			#endif
		}

		while ((now = SDL_GetPerformanceCounter ()) < deadline)
			LIME_PAUSE ();
	}


	SDLApplication::SDLApplication () {

		initFlags = SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_TIMER | SDL_INIT_JOYSTICK;
		#if defined(LIME_MOJOAL) || defined(LIME_OPENALSOFT)
		initFlags |= SDL_INIT_AUDIO;
		#endif

		if (SDL_Init (initFlags) != 0) {

			printf ("Could not initialize SDL: %s.\n", SDL_GetError ());

		}

		SDL_LogSetPriority (SDL_LOG_CATEGORY_APPLICATION, SDL_LOG_PRIORITY_WARN);

		currentApplication = this;
		framePeriod = 50.0;
		renderFramePeriod = 1000.0 / 60.0;
		lockRender = false;

		currentUpdate = 0;
		lastUpdate = 0;
		nextUpdate = 0;

		ApplicationEvent applicationEvent;
		ClipboardEvent clipboardEvent;
		DropEvent dropEvent;
		GamepadEvent gamepadEvent;
		JoystickEvent joystickEvent;
		KeyEvent keyEvent;
		MouseEvent mouseEvent;
		OrientationEvent orientationEvent;
		RenderEvent renderEvent;
		SensorEvent sensorEvent;
		TextEvent textEvent;
		TouchEvent touchEvent;
		WindowEvent windowEvent;

		SDL_EventState (SDL_DROPFILE, SDL_ENABLE);
		SDLJoystick::Init ();

		#if defined(_WIN32) || defined(HX_MACOS)
		SDL_AddEventWatch (HandleEventWatch, this);
		#endif

		#ifdef HX_MACOS
		CFURLRef resourcesURL = CFBundleCopyResourcesDirectoryURL (CFBundleGetMainBundle ());
		char path[PATH_MAX];

		if (CFURLGetFileSystemRepresentation (resourcesURL, TRUE, (UInt8 *)path, PATH_MAX)) {

			chdir (path);

		}

		CFRelease (resourcesURL);
		#endif

	}


	SDLApplication::~SDLApplication () {

		#if defined(_WIN32) || defined(HX_MACOS)
		SDL_DelEventWatch (HandleEventWatch, this);
		#endif

	}


	int SDLApplication::Exec () {
		
		#if defined(HX_WINDOWS) && !defined(HX_WINRT)
		timeBeginPeriod (1);
		EnableWindowsGameThreadPriority ();
		#endif

		Init ();

		#ifdef EMSCRIPTEN
		emscripten_cancel_main_loop ();
		emscripten_set_main_loop (UpdateFrame, 0, 0);
		emscripten_set_main_loop_timing (EM_TIMING_RAF, 1);
		#endif

		#if defined(IPHONE) || defined(EMSCRIPTEN)

		return 0;

		#else

		while (active) {

			Update ();

		}

		int result = Quit ();
		#if defined(HX_WINDOWS) && !defined(HX_WINRT)
		timeEndPeriod (1);
		#endif
		return result;

		#endif

	}


	void SDLApplication::HandleEvent (SDL_Event* event) {

		#if defined(IPHONE) || defined(EMSCRIPTEN)

		int top = 0;
		gc_set_top_of_stack(&top,false);

		#endif

		switch (event->type) {

			case SDL_USEREVENT:

				if (!inBackground) {
					if (!hrInit) {
						perfFreq = SDL_GetPerformanceFrequency ();
						lastPerfCounter = SDL_GetPerformanceCounter ();
						periodPerfTicks = MsToPerfTicks (framePeriod, perfFreq);
						nextPerfCounter = lastPerfCounter + periodPerfTicks;
						lastRenderPerfCounter = lastPerfCounter;
						periodRenderPerfTicks = MsToPerfTicks (renderFramePeriod, perfFreq);
						nextRenderPerfCounter = lastRenderPerfCounter + periodRenderPerfTicks;
						hrInit = true;
					}

					uint64_t nowPerf = SDL_GetPerformanceCounter ();

					if (event->user.code == 0) { // Update
						lastPerfCounter = nowPerf;
						lastUpdate = (double)nowPerf * 1000.0 / (double)perfFreq;
						accumulator = 0.0;

						applicationEvent.type = UPDATE;
						applicationEvent.deltaTime = framePeriod;
						ApplicationEvent::Dispatch (&applicationEvent);

						renderEvent.type = RENDER_UPDATE;
						RenderEvent::Dispatch (&renderEvent);

						if (!lockRender) {
							const int maxPending = RenderThread::effectiveMaxPendingFrames.load (std::memory_order_acquire);
							if (!OpenGLBindings::isMultiThreaded || !OpenGLBindings::renderThread || !OpenGLBindings::renderThread->IsRunning() || RenderThread::activePendingFrames.load (std::memory_order_acquire) < maxPending) {
								renderEvent.type = RENDER;
								PerformanceMonitor::Instance().StartFrame();
								RenderEvent::Dispatch (&renderEvent);
							}
						}

					} else if (event->user.code == 1) { // Render
						if (!lockRender) break;

						const int maxPending = RenderThread::effectiveMaxPendingFrames.load (std::memory_order_acquire);
						const bool dwmActive = RenderThread::dwmWindowedSyncActive.load (std::memory_order_acquire);
						if (OpenGLBindings::isMultiThreaded && OpenGLBindings::renderThread && OpenGLBindings::renderThread->IsRunning() && RenderThread::activePendingFrames.load (std::memory_order_acquire) >= maxPending) {
							if (!dwmActive) {
								RenderThread::hasPendingRenderRequest.store (true, std::memory_order_release);
							}
							break;
						}

						const bool fromRenderThreadWakeup = (event->user.data1 != NULL);
						if (fromRenderThreadWakeup) {
							if (dwmActive) {
								break;
							}
							const uint64_t minGap = (periodRenderPerfTicks * 3) / 4;
							if (nowPerf >= lastRenderPerfCounter && (nowPerf - lastRenderPerfCounter) < minGap) {
								break;
							}
						}

						lastRenderPerfCounter = nowPerf;
						accumulatorRender = 0.0;

						renderEvent.type = RENDER;
						PerformanceMonitor::Instance().StartFrame();
						RenderEvent::Dispatch (&renderEvent);

						if (fromRenderThreadWakeup) {
							uint64_t afterWake = SDL_GetPerformanceCounter ();
							ScheduleNextRenderDeadline (afterWake, nowPerf, false);
						}
					}
				}
				
				
				break;

			case SDL_APP_WILLENTERBACKGROUND:

				inBackground = true;
				SetDwmSyncState (false);
				SDLWindow::PauseRendering();

				windowEvent.type = WINDOW_DEACTIVATE;
				WindowEvent::Dispatch (&windowEvent);
				break;

			case SDL_APP_WILLENTERFOREGROUND:

				break;

			case SDL_APP_DIDENTERFOREGROUND:

				SDLWindow::ResumeRendering();
				windowEvent.type = WINDOW_ACTIVATE;
				WindowEvent::Dispatch (&windowEvent);

				inBackground = false;
				break;

			case SDL_CLIPBOARDUPDATE:

				ProcessClipboardEvent (event);
				break;

			case SDL_CONTROLLERAXISMOTION:
			case SDL_CONTROLLERBUTTONDOWN:
			case SDL_CONTROLLERBUTTONUP:
			case SDL_CONTROLLERDEVICEADDED:
			case SDL_CONTROLLERDEVICEREMOVED:

				ProcessGamepadEvent (event);
				break;

			case SDL_DISPLAYEVENT:

				switch (event->display.event) {

					case SDL_DISPLAYEVENT_ORIENTATION:

						// this is the orientation of what is rendered, which
						// may not exactly match the orientation of the device,
						// if the app was locked to portrait or landscape.
						orientationEvent.type = DISPLAY_ORIENTATION_CHANGE;
						orientationEvent.orientation = event->display.data1;
						orientationEvent.display = event->display.display;
						OrientationEvent::Dispatch (&orientationEvent);

						break;

				}
				break;

			case SDL_DROPFILE:

				ProcessDropEvent (event);
				break;

			case SDL_FINGERMOTION:
			case SDL_FINGERDOWN:
			case SDL_FINGERUP:

				ProcessTouchEvent (event);
				break;

			case SDL_JOYAXISMOTION:

				if (SDLJoystick::IsAccelerometer (event->jaxis.which)) {

					ProcessSensorEvent (event);

				} else {

					ProcessJoystickEvent (event);

				}

				break;

			case SDL_JOYBALLMOTION:
			case SDL_JOYBUTTONDOWN:
			case SDL_JOYBUTTONUP:
			case SDL_JOYHATMOTION:
			case SDL_JOYDEVICEADDED:
			case SDL_JOYDEVICEREMOVED:

				ProcessJoystickEvent (event);
				break;

			case SDL_KEYDOWN:
			case SDL_KEYUP:

				ProcessKeyEvent (event);
				break;

			case SDL_MOUSEMOTION:
			case SDL_MOUSEBUTTONDOWN:
			case SDL_MOUSEBUTTONUP:
				ProcessMouseEvent (event);
				break;

			case SDL_MOUSEWHEEL:

				ProcessMouseEvent (event);
				break;

			#ifndef EMSCRIPTEN
			case SDL_RENDER_DEVICE_RESET:

				SDLWindow::OnRenderDeviceReset();

				renderEvent.type = RENDER_CONTEXT_LOST;
				RenderEvent::Dispatch (&renderEvent);

				renderEvent.type = RENDER_CONTEXT_RESTORED;
				RenderEvent::Dispatch (&renderEvent);

				renderEvent.type = RENDER;
				break;
			#endif

            case SDL_TEXTINPUT:
            case SDL_TEXTEDITING:
            case SDL_TEXTEDITING_EXT:

                ProcessTextEvent (event);
                break;

			case SDL_WINDOWEVENT:

				switch (event->window.event) {

					case SDL_WINDOWEVENT_ENTER:
					case SDL_WINDOWEVENT_LEAVE:
					case SDL_WINDOWEVENT_FOCUS_LOST:

						ProcessWindowEvent (event);
						break;

					case SDL_WINDOWEVENT_HIDDEN:
					case SDL_WINDOWEVENT_MINIMIZED:

						MarkDwmRefresh ();
						SetDwmSyncState (false);
						ProcessWindowEvent (event);
						break;

					case SDL_WINDOWEVENT_SHOWN:
					case SDL_WINDOWEVENT_FOCUS_GAINED:
					case SDL_WINDOWEVENT_MAXIMIZED:
					case SDL_WINDOWEVENT_MOVED:
					case SDL_WINDOWEVENT_RESTORED:

						MarkDwmRefresh ();
						ProcessWindowEvent (event);
						break;

					case SDL_WINDOWEVENT_EXPOSED:

						ProcessWindowEvent (event);

						if (!inBackground) {
							RenderEvent::Dispatch (&renderEvent);
						}

						break;

					case SDL_WINDOWEVENT_SIZE_CHANGED:

						MarkDwmRefresh ();
						ProcessWindowEvent (event);

						if (!inBackground) {
							RenderEvent::Dispatch (&renderEvent);
						}

						break;

					case SDL_WINDOWEVENT_CLOSE:

						ProcessWindowEvent (event);

						// Avoid handling SDL_QUIT if in response to window.close
						SDL_Event event;

						if (SDL_PollEvent (&event)) {

							if (event.type != SDL_QUIT) {

								HandleEvent (&event);

							}

						}
						break;

				}

				break;

			case SDL_QUIT:

				active = false;
				break;

		}

	}


	void SDLApplication::Init () {

		active = true;
		if (!hrInit) {
			perfFreq = SDL_GetPerformanceFrequency ();
			hrInit = true;
		}
		uint64_t now = SDL_GetPerformanceCounter ();
		lastPerfCounter = now;
		nextPerfCounter = now + periodPerfTicks;
		lastRenderPerfCounter = now;
		nextRenderPerfCounter = now + periodRenderPerfTicks;
		
		double nowMs = (double)now * 1000.0 / (double)perfFreq;
		lastUpdate = nowMs;
		currentUpdate = nowMs;
		nextUpdate = nowMs + framePeriod;

	}


	void SDLApplication::ProcessClipboardEvent (SDL_Event* event) {

		if (ClipboardEvent::callback) {

			clipboardEvent.type = CLIPBOARD_UPDATE;

			ClipboardEvent::Dispatch (&clipboardEvent);

		}

	}


	void SDLApplication::ProcessDropEvent (SDL_Event* event) {

		if (DropEvent::callback) {

			dropEvent.type = DROP_FILE;
			dropEvent.file = (vbyte*)event->drop.file;

			DropEvent::Dispatch (&dropEvent);
			SDL_free (dropEvent.file);

		}

	}


	void SDLApplication::ProcessGamepadEvent (SDL_Event* event) {

		if (GamepadEvent::callback) {

			switch (event->type) {

				case SDL_CONTROLLERAXISMOTION:

					if (gamepadsAxisMap[event->caxis.which].empty ()) {

						gamepadsAxisMap[event->caxis.which][event->caxis.axis] = event->caxis.value;

					} else if (gamepadsAxisMap[event->caxis.which][event->caxis.axis] == event->caxis.value) {

						break;

					}

					gamepadEvent.type = GAMEPAD_AXIS_MOVE;
					gamepadEvent.axis = event->caxis.axis;
					gamepadEvent.id = event->caxis.which;

					if (event->caxis.value > -analogAxisDeadZone && event->caxis.value < analogAxisDeadZone) {

						if (gamepadsAxisMap[event->caxis.which][event->caxis.axis] != 0) {

							gamepadsAxisMap[event->caxis.which][event->caxis.axis] = 0;
							gamepadEvent.axisValue = 0;
							GamepadEvent::Dispatch (&gamepadEvent);

						}

						break;

					}

					gamepadsAxisMap[event->caxis.which][event->caxis.axis] = event->caxis.value;
					gamepadEvent.axisValue = event->caxis.value / (event->caxis.value > 0 ? 32767.0 : 32768.0);

					GamepadEvent::Dispatch (&gamepadEvent);
					break;

				case SDL_CONTROLLERBUTTONDOWN:

					gamepadEvent.type = GAMEPAD_BUTTON_DOWN;
					gamepadEvent.button = event->cbutton.button;
					gamepadEvent.id = event->cbutton.which;

					GamepadEvent::Dispatch (&gamepadEvent);
					break;

				case SDL_CONTROLLERBUTTONUP:

					gamepadEvent.type = GAMEPAD_BUTTON_UP;
					gamepadEvent.button = event->cbutton.button;
					gamepadEvent.id = event->cbutton.which;

					GamepadEvent::Dispatch (&gamepadEvent);
					break;

				case SDL_CONTROLLERDEVICEADDED:

					if (SDLGamepad::Connect (event->cdevice.which)) {

						gamepadEvent.type = GAMEPAD_CONNECT;
						gamepadEvent.id = SDLGamepad::GetInstanceID (event->cdevice.which);

						GamepadEvent::Dispatch (&gamepadEvent);

					}

					break;

				case SDL_CONTROLLERDEVICEREMOVED: {

					gamepadEvent.type = GAMEPAD_DISCONNECT;
					gamepadEvent.id = event->cdevice.which;

					GamepadEvent::Dispatch (&gamepadEvent);
					SDLGamepad::Disconnect (event->cdevice.which);
					break;

				}

			}

		}

	}


	void SDLApplication::ProcessJoystickEvent (SDL_Event* event) {

		if (JoystickEvent::callback) {

			switch (event->type) {

				case SDL_JOYAXISMOTION:

					if (!SDLJoystick::IsAccelerometer (event->jaxis.which)) {

						joystickEvent.type = JOYSTICK_AXIS_MOVE;
						joystickEvent.index = event->jaxis.axis;
						joystickEvent.x = event->jaxis.value / (event->jaxis.value > 0 ? 32767.0 : 32768.0);
						joystickEvent.id = event->jaxis.which;

						JoystickEvent::Dispatch (&joystickEvent);

					}
					break;


				case SDL_JOYBUTTONDOWN:

					if (!SDLJoystick::IsAccelerometer (event->jbutton.which)) {

						joystickEvent.type = JOYSTICK_BUTTON_DOWN;
						joystickEvent.index = event->jbutton.button;
						joystickEvent.id = event->jbutton.which;

						JoystickEvent::Dispatch (&joystickEvent);

					}
					break;

				case SDL_JOYBUTTONUP:

					if (!SDLJoystick::IsAccelerometer (event->jbutton.which)) {

						joystickEvent.type = JOYSTICK_BUTTON_UP;
						joystickEvent.index = event->jbutton.button;
						joystickEvent.id = event->jbutton.which;

						JoystickEvent::Dispatch (&joystickEvent);

					}
					break;

				case SDL_JOYHATMOTION:

					if (!SDLJoystick::IsAccelerometer (event->jhat.which)) {

						joystickEvent.type = JOYSTICK_HAT_MOVE;
						joystickEvent.index = event->jhat.hat;
						joystickEvent.eventValue = event->jhat.value;
						joystickEvent.id = event->jhat.which;

						JoystickEvent::Dispatch (&joystickEvent);

					}
					break;

				case SDL_JOYDEVICEADDED:

					if (SDLJoystick::Connect (event->jdevice.which)) {

						joystickEvent.type = JOYSTICK_CONNECT;
						joystickEvent.id = SDLJoystick::GetInstanceID (event->jdevice.which);

						JoystickEvent::Dispatch (&joystickEvent);

					}
					break;

				case SDL_JOYDEVICEREMOVED:

					if (!SDLJoystick::IsAccelerometer (event->jdevice.which)) {

						joystickEvent.type = JOYSTICK_DISCONNECT;
						joystickEvent.id = event->jdevice.which;

						JoystickEvent::Dispatch (&joystickEvent);
						SDLJoystick::Disconnect (event->jdevice.which);

					}
					break;

			}

		}

	}


	void SDLApplication::ProcessKeyEvent (SDL_Event* event) {

		if (KeyEvent::callback) {

			switch (event->type) {

				case SDL_KEYDOWN: keyEvent.type = KEY_DOWN; break;
				case SDL_KEYUP: keyEvent.type = KEY_UP; break;

			}

			keyEvent.keyCode = event->key.keysym.sym;
			keyEvent.modifier = event->key.keysym.mod;
			keyEvent.windowID = event->key.windowID;

			if (keyEvent.type == KEY_DOWN) {

				if (keyEvent.keyCode == SDLK_CAPSLOCK) keyEvent.modifier |= KMOD_CAPS;
				if (keyEvent.keyCode == SDLK_LALT) keyEvent.modifier |= KMOD_LALT;
				if (keyEvent.keyCode == SDLK_LCTRL) keyEvent.modifier |= KMOD_LCTRL;
				if (keyEvent.keyCode == SDLK_LGUI) keyEvent.modifier |= KMOD_LGUI;
				if (keyEvent.keyCode == SDLK_LSHIFT) keyEvent.modifier |= KMOD_LSHIFT;
				if (keyEvent.keyCode == SDLK_MODE) keyEvent.modifier |= KMOD_MODE;
				if (keyEvent.keyCode == SDLK_NUMLOCKCLEAR) keyEvent.modifier |= KMOD_NUM;
				if (keyEvent.keyCode == SDLK_RALT) keyEvent.modifier |= KMOD_RALT;
				if (keyEvent.keyCode == SDLK_RCTRL) keyEvent.modifier |= KMOD_RCTRL;
				if (keyEvent.keyCode == SDLK_RGUI) keyEvent.modifier |= KMOD_RGUI;
				if (keyEvent.keyCode == SDLK_RSHIFT) keyEvent.modifier |= KMOD_RSHIFT;

			}

			KeyEvent::Dispatch (&keyEvent);

		}

	}


	void SDLApplication::ProcessMouseEvent (SDL_Event* event) {

		if (MouseEvent::callback) {

			switch (event->type) {

				case SDL_MOUSEMOTION:

					mouseEvent.type = MOUSE_MOVE;
					mouseEvent.x = event->motion.x;
					mouseEvent.y = event->motion.y;
					mouseEvent.movementX = event->motion.xrel;
					mouseEvent.movementY = event->motion.yrel;
					break;

				case SDL_MOUSEBUTTONDOWN:

					SDL_CaptureMouse (SDL_TRUE);

					mouseEvent.type = MOUSE_DOWN;
					mouseEvent.button = event->button.button - 1;
					mouseEvent.x = event->button.x;
					mouseEvent.y = event->button.y;
					mouseEvent.clickCount = event->button.clicks;
					break;

				case SDL_MOUSEBUTTONUP:

					SDL_CaptureMouse (SDL_FALSE);

					mouseEvent.type = MOUSE_UP;
					mouseEvent.button = event->button.button - 1;
					mouseEvent.x = event->button.x;
					mouseEvent.y = event->button.y;
					mouseEvent.clickCount = event->button.clicks;
					break;

				case SDL_MOUSEWHEEL:

					mouseEvent.type = MOUSE_WHEEL;

					if (event->wheel.direction == SDL_MOUSEWHEEL_FLIPPED) {

						mouseEvent.x = -event->wheel.x;
						mouseEvent.y = -event->wheel.y;

					} else {

						mouseEvent.x = event->wheel.x;
						mouseEvent.y = event->wheel.y;

					}
					break;

			}

			mouseEvent.windowID = event->button.windowID;
			MouseEvent::Dispatch (&mouseEvent);

		}

	}


	void SDLApplication::ProcessSensorEvent (SDL_Event* event) {

		if (SensorEvent::callback) {

			double value = event->jaxis.value / 32767.0f;

			switch (event->jaxis.axis) {

				case 0: sensorEvent.x = value; break;
				case 1: sensorEvent.y = value; break;
				case 2: sensorEvent.z = value; break;
				default: break;

			}

			SensorEvent::Dispatch (&sensorEvent);

		}

	}


void SDLApplication::ProcessTextEvent (SDL_Event* event) {

    if (TextEvent::callback) {

        switch (event->type) {

            case SDL_TEXTINPUT:

                textEvent.type = TEXT_INPUT;
                break;

            case SDL_TEXTEDITING:

                textEvent.type = TEXT_EDIT;
                textEvent.start = event->edit.start;
                textEvent.length = event->edit.length;
                break;

            case SDL_TEXTEDITING_EXT:

                textEvent.type = TEXT_EDIT;
                textEvent.start = event->editExt.start;
                textEvent.length = event->editExt.length;
                if (textEvent.text) {
                    free(textEvent.text);
                }
                {
                    const char* extText = event->editExt.text;
                    size_t n = strlen(extText);
                    textEvent.text = (vbyte*)malloc(n + 1);
                    memcpy(textEvent.text, extText, n + 1);
                    SDL_free(event->editExt.text);
                }
                textEvent.windowID = event->editExt.windowID;
                TextEvent::Dispatch(&textEvent);
                return;

        }

        if (textEvent.text) {

            free (textEvent.text);

        }

        textEvent.text = (vbyte*)malloc (strlen (event->text.text) + 1);
        strcpy ((char*)textEvent.text, event->text.text);

        textEvent.windowID = event->text.windowID;
        TextEvent::Dispatch (&textEvent);

    }

}


	void SDLApplication::ProcessTouchEvent (SDL_Event* event) {

		if (TouchEvent::callback) {

			switch (event->type) {

				case SDL_FINGERMOTION:

					touchEvent.type = TOUCH_MOVE;
					break;

				case SDL_FINGERDOWN:

					touchEvent.type = TOUCH_START;
					break;

				case SDL_FINGERUP:

					touchEvent.type = TOUCH_END;
					break;

			}

			touchEvent.x = event->tfinger.x;
			touchEvent.y = event->tfinger.y;
			touchEvent.id = event->tfinger.fingerId;
			touchEvent.dx = event->tfinger.dx;
			touchEvent.dy = event->tfinger.dy;
			touchEvent.pressure = event->tfinger.pressure;
			touchEvent.device = event->tfinger.touchId;

			TouchEvent::Dispatch (&touchEvent);

		}

	}


	void SDLApplication::ProcessWindowEvent (SDL_Event* event) {

		if (WindowEvent::callback) {

			switch (event->window.event) {

				case SDL_WINDOWEVENT_SHOWN: windowEvent.type = WINDOW_SHOW; break;
				case SDL_WINDOWEVENT_CLOSE: windowEvent.type = WINDOW_CLOSE; break;
				case SDL_WINDOWEVENT_HIDDEN: windowEvent.type = WINDOW_HIDE; break;
				case SDL_WINDOWEVENT_ENTER: windowEvent.type = WINDOW_ENTER; break;
				case SDL_WINDOWEVENT_FOCUS_GAINED: windowEvent.type = WINDOW_FOCUS_IN; break;
				case SDL_WINDOWEVENT_FOCUS_LOST: windowEvent.type = WINDOW_FOCUS_OUT; break;
				case SDL_WINDOWEVENT_LEAVE: windowEvent.type = WINDOW_LEAVE; break;
				case SDL_WINDOWEVENT_MAXIMIZED: windowEvent.type = WINDOW_MAXIMIZE; break;
				case SDL_WINDOWEVENT_MINIMIZED: windowEvent.type = WINDOW_MINIMIZE; break;
				case SDL_WINDOWEVENT_EXPOSED: windowEvent.type = WINDOW_EXPOSE; break;

				case SDL_WINDOWEVENT_MOVED:

					windowEvent.type = WINDOW_MOVE;
					windowEvent.x = event->window.data1;
					windowEvent.y = event->window.data2;
					break;

				case SDL_WINDOWEVENT_SIZE_CHANGED:

					windowEvent.type = WINDOW_RESIZE;
					windowEvent.width = event->window.data1;
					windowEvent.height = event->window.data2;
					break;

				case SDL_WINDOWEVENT_RESTORED: windowEvent.type = WINDOW_RESTORE; break;

			}

			windowEvent.windowID = event->window.windowID;
			WindowEvent::Dispatch (&windowEvent);

		}

	}


	int SDLApplication::Quit () {

		applicationEvent.type = EXIT;
		ApplicationEvent::Dispatch (&applicationEvent);

		SDL_QuitSubSystem (initFlags);

		SDL_Quit ();

		return 0;

	}


	void SDLApplication::RegisterWindow (SDLWindow *window) {

		#ifdef IPHONE
		SDL_iPhoneSetAnimationCallback (window->sdlWindow, 1, UpdateFrame, NULL);
		#endif

	}


	void SDLApplication::SetFrameRate (double frameRate) {

		accumulator = 0.0;
		MarkDwmRefresh ();
		#ifdef _WIN32
		frameRate = FrameRateOverride ("NOVAFLARE_UPDATE_RATE", frameRate);
		#endif

		if (frameRate > 0) {

			framePeriod = 1000.0 / frameRate;
			if (perfFreq) periodPerfTicks = MsToPerfTicks (framePeriod, perfFreq);

		} else {

			framePeriod = 1000.0;
			if (perfFreq) periodPerfTicks = MsToPerfTicks (framePeriod, perfFreq);

		}
		if (perfFreq) {
			lastPerfCounter = SDL_GetPerformanceCounter ();
			ScheduleNextUpdateDeadline (lastPerfCounter, 0, lockRender);
		}
	}


	void SDLApplication::SetRenderFrameRate (double frameRate) {

		accumulatorRender = 0.0;
		MarkDwmRefresh ();
		#ifdef _WIN32
		frameRate = FrameRateOverride ("NOVAFLARE_DRAW_RATE", frameRate);
		#endif

		if (frameRate > 0) {

			renderFramePeriod = 1000.0 / frameRate;
			if (perfFreq) periodRenderPerfTicks = MsToPerfTicks (renderFramePeriod, perfFreq);

		} else {

			renderFramePeriod = 1000.0;
			if (perfFreq) periodRenderPerfTicks = MsToPerfTicks (renderFramePeriod, perfFreq);

		}
		if (perfFreq) {
			lastRenderPerfCounter = SDL_GetPerformanceCounter ();
			ScheduleNextRenderDeadline (lastRenderPerfCounter, 0, true);
		}

	}


	void SDLApplication::SetLockRender (bool split) {

		#ifdef _WIN32
		const char* overrideValue = std::getenv ("NOVAFLARE_SPLIT_RENDER");
		if (overrideValue != NULL) {
			if (overrideValue[0] == '1' && overrideValue[1] == '\0') split = true;
			if (overrideValue[0] == '0' && overrideValue[1] == '\0') split = false;
		}
		#endif
		lockRender = split;
		MarkDwmRefresh ();
		if (split) {
			accumulatorRender = 0;
			if (perfFreq) {
				lastRenderPerfCounter = SDL_GetPerformanceCounter ();
				ScheduleNextRenderDeadline (lastRenderPerfCounter, 0, true);
			}
		}

	}


	static SDL_TimerID timerID = 0;
	bool timerActive = false;
	bool firstTime = true;

	Uint32 OnTimer (Uint32 interval, void *) {

		SDL_Event event;
		SDL_UserEvent userevent;
		userevent.type = SDL_USEREVENT;
		userevent.code = 0;
		userevent.data1 = NULL;
		userevent.data2 = NULL;
		event.type = SDL_USEREVENT;
		event.user = userevent;

		timerActive = false;
		timerID = 0;

		SDL_PushEvent (&event);

		return 0;

	}


	bool SDLApplication::Update () {

		SDL_Event event;
		event.type = -1;

		#if (!defined (IPHONE) && !defined (EMSCRIPTEN))

		if (active) {
			if (firstTime) {
				firstTime = false;
			} else {
				if (SDL_PollEvent (&event)) {
					HandleEvent (&event);
					event.type = -1;
					if (!active)
						return active;
				}
			}

		#endif

		while (SDL_PollEvent (&event)) {

			HandleEvent (&event);
			event.type = -1;
			if (!active)
				return active;

		}
		
		if (!hrInit) {
			perfFreq = SDL_GetPerformanceFrequency ();
			lastPerfCounter = SDL_GetPerformanceCounter ();
			periodPerfTicks = MsToPerfTicks (framePeriod, perfFreq);
			nextPerfCounter = lastPerfCounter + periodPerfTicks;
			lastRenderPerfCounter = lastPerfCounter;
			periodRenderPerfTicks = MsToPerfTicks (renderFramePeriod, perfFreq);
			nextRenderPerfCounter = lastRenderPerfCounter + periodRenderPerfTicks;
			hrInit = true;
		}

		uint64_t nowPerf = SDL_GetPerformanceCounter ();
		double nowMs = (double)nowPerf * 1000.0 / (double)perfFreq;
		currentUpdate = (Uint32)nowMs;

		#if defined (IPHONE) || defined (EMSCRIPTEN)

			if (nowMs >= nextUpdate) {

				event.type = SDL_USEREVENT;
				event.user.code = 0;
				event.user.data1 = NULL;
				event.user.data2 = NULL;
				HandleEvent (&event);
				event.type = -1;

			}

		#else
			bool updatePending = (nowPerf >= nextPerfCounter);
			bool renderPending = lockRender &&
				(nowPerf >= nextRenderPerfCounter);

			if (updatePending) {
				const uint64_t prevUpdateTarget = nextPerfCounter;
				SDL_Event ev;
				ev.type = SDL_USEREVENT;
				ev.user.code = 0;
				ev.user.data1 = NULL;
				ev.user.data2 = NULL;
				
				HandleEvent (&ev);
				
				uint64_t afterUpdatePerf = SDL_GetPerformanceCounter ();
				ScheduleNextUpdateDeadline (afterUpdatePerf, prevUpdateTarget, lockRender);
			}

			if (renderPending) {
				const uint64_t prevRenderTarget = nextRenderPerfCounter;
				SDL_Event ev;
				ev.type = SDL_USEREVENT;
				ev.user.code = 1;
				ev.user.data1 = NULL;
				ev.user.data2 = NULL;
				
				HandleEvent (&ev);
				
				uint64_t afterRenderPerf = SDL_GetPerformanceCounter ();
				ScheduleNextRenderDeadline (afterRenderPerf, prevRenderTarget, false);
			}

			if (!updatePending && !renderPending) {
				uint64_t nextEventCounter = lockRender &&
					nextRenderPerfCounter < nextPerfCounter
					? nextRenderPerfCounter : nextPerfCounter;
				WaitForFrameDeadline (nextEventCounter, perfFreq);
			}
		}

		#endif

		return active;

	}


	void SDLApplication::UpdateFrame () {

		#ifdef EMSCRIPTEN
		System::GCTryExitBlocking ();
		#endif

		currentApplication->Update ();

		#ifdef EMSCRIPTEN
		System::GCTryEnterBlocking ();
		#endif

	}


	void SDLApplication::UpdateFrame (void*) {

		UpdateFrame ();

	}


	#if defined(_WIN32) || defined(HX_MACOS)
	int SDLCALL SDLApplication::HandleEventWatch (void *userdata, SDL_Event *event) {

		SDLApplication *app = (SDLApplication*)userdata;

		if (event->type == SDL_WINDOWEVENT && (
			event->window.event == SDL_WINDOWEVENT_RESIZED ||
			event->window.event == SDL_WINDOWEVENT_SIZE_CHANGED ||
			event->window.event == SDL_WINDOWEVENT_MOVED ||
			event->window.event == SDL_WINDOWEVENT_EXPOSED)) {
			/*
			SDL_Event userEvent;
			userEvent.type = SDL_USEREVENT;
			userEvent.user.code = 0;
			userEvent.user.data1 = NULL;
			userEvent.user.data2 = NULL;
			app->HandleEvent (&userEvent);
			*/

		}

		return 0;

	}
	#endif


	int SDLApplication::WaitEvent (SDL_Event *event) {

		#if defined(HX_MACOS)

		System::GCEnterBlocking ();
		int result = SDL_WaitEvent (event);
		System::GCExitBlocking ();
		return result;

		#elif defined(ANDROID)

		System::GCEnterBlocking ();
		int result = SDL_PollEvent (event);
		System::GCExitBlocking ();
		return result;

		#else

		bool isBlocking = false;

		for(;;) {

			SDL_PumpEvents ();

			switch (SDL_PeepEvents (event, 1, SDL_GETEVENT, SDL_FIRSTEVENT, SDL_LASTEVENT)) {

				case -1:

					if (isBlocking) System::GCExitBlocking ();
					return 0;

				case 1:

					if (isBlocking) System::GCExitBlocking ();
					return 1;

				default:

					if (!isBlocking) System::GCEnterBlocking ();
					isBlocking = true;
					LIME_PAUSE();
					SDL_Delay (1);
					break;

			}

		}

		#endif

	}


	Application* CreateApplication () {

		return new SDLApplication ();

	}


}


#ifdef ANDROID
int SDL_main (int argc, char *argv[]) { return 0; }
#endif
