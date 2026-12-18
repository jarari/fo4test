#include "FrameWarp.h"

#include "UpscalingMenu.h"
#include "Util.h"
#include <algorithm>
#include <cmath>

namespace FrameWarp
{
	namespace
	{
		// Observe the counts the game consumed. Do not consume events or depend
		// on private BSPCMouseDevice offsets, which vary between runtimes.
		struct Mouse : RE::PlayerInputHandler
		{
			using PlayerInputHandler::PlayerInputHandler;
			static inline std::atomic<int> x{}, y{};

			bool ShouldHandleEvent(const RE::InputEvent* event) override
			{
				return event && event->As<RE::MouseMoveEvent>();
			}

			void OnMouseMoveEvent(const RE::MouseMoveEvent* move) override
			{
				x.fetch_add(move->mouseInputX, std::memory_order_relaxed);
				y.fetch_add(move->mouseInputY, std::memory_order_relaxed);
			}
		};

		// Input can arrive one render frame before its camera update. Measure
		// short runs including the first quiet frame, separately on each axis.
		struct Axis
		{
			float gain{}, rotation{};
			int64_t counts{};
			unsigned frames{}, matches{}, misses{}, unanswered{};

			void Learn(float sample)
			{
				if (!std::isfinite(sample) || std::abs(sample) < 1e-6f || std::abs(sample) > 0.02f ||
					(matches && std::abs(sample - gain) > 0.35f * std::abs(gain))) {
					if (++misses >= 2) *this = {};
					return;
				}
				gain = matches ? gain + 0.2f * (sample - gain) : sample;
				++matches;
				misses = 0;
			}

			float Turn(float delta, int consumed, int late)
			{
				if (consumed) unanswered = 0;
				if (consumed || frames) {
					counts += consumed;
					rotation += delta;
					if (++frames >= 6 || !consumed) {
						if (std::abs(counts) >= 3) Learn(rotation / static_cast<float>(counts));
						counts = frames = 0;
						rotation = 0;
					}
				}
				// Raw messages can still arrive while the game ignores this mouse.
				if (late && !consumed && unanswered < 3) ++unanswered;
				if (matches < 2 || misses || unanswered >= 3) return 0;
				return gain * late;
			}
		};

		// Only the window thread owns these messages. Dispatch every packet to
		// the game exactly once so its next simulation still sees the motion.
		POINT ReadLateMouse(HWND window)
		{
			POINT counts{};
			MSG msg{};
			for (int i = 0; i < 256 && PeekMessageW(&msg, window, WM_INPUT, WM_INPUT, PM_REMOVE | PM_QS_INPUT); ++i) {
				if (msg.message == WM_QUIT) {
					PostQuitMessage(static_cast<int>(msg.wParam));
					return {};
				}
				RAWINPUT packet{};
				UINT size = sizeof(packet);
				if (msg.message == WM_INPUT && GetRawInputData(reinterpret_cast<HRAWINPUT>(msg.lParam), RID_INPUT,
					&packet, &size, sizeof(RAWINPUTHEADER)) != UINT(-1) &&
					packet.header.dwType == RIM_TYPEMOUSE && !(packet.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
					counts.x += packet.data.mouse.lLastX;
					counts.y += packet.data.mouse.lLastY;
				}
				DispatchMessageW(&msg);
			}
			return counts;
		}
	}

	void RegisterInput()
	{
		auto* controls = RE::PlayerControls::GetSingleton();
		if (!controls) return;
		static Mouse mouse(controls->data);
		if (std::ranges::find(controls->handlers, &mouse) == controls->handlers.end()) {
			controls->RegisterHandler(&mouse);
			logger::info("[Reflex 2] Observing game mouse events for sensitivity calibration");
		}
	}

	std::optional<Turn> Sample(HWND window, uint32_t frame)
	{
		using namespace DirectX;
		static uint32_t lastFrame = UINT32_MAX;
		static float heading{}, elevation{}, zoom{};
		static bool orbit{};
		static Axis x, y;
		if (frame == lastFrame || !window || GetWindowThreadProcessId(window, nullptr) != GetCurrentThreadId()) return {};
		const int dx = Mouse::x.exchange(0), dy = Mouse::y.exchange(0);
		const auto* ui = RE::UI::GetSingleton();
		const auto* controls = RE::PlayerControls::GetSingleton();
		const auto* map = RE::ControlMap::GetSingleton();
		const auto* camera = RE::PlayerCamera::GetSingleton();
		if (!controls || controls->blockPlayerInput || !map || map->ignoreKeyboardMouse ||
			!ui || ui->menuMode || ui->freezeFramePause || UpscalingMenu::IsOpen() || GetForegroundWindow() != window ||
			!camera || !camera->currentState) return {};
		const bool third = camera->currentState == camera->cameraStates[RE::CameraStates::k3rdPerson];
		if (!third && camera->currentState != camera->cameraStates[RE::CameraStates::kFirstPerson] &&
			camera->currentState != camera->cameraStates[RE::CameraStates::kIronSights]) return {};

		const auto late = ReadLateMouse(window);
		const auto* state = Util::GetWorldCameraStateData();
		if (!state) return {};
		const auto& view = state->camViewData;
		const auto vp = Util::ToXMMatrix(view.viewProjUnjittered);
		const auto forward = XMVector3Normalize(view.viewDir);
		const float fx = XMVectorGetX(forward), fy = XMVectorGetY(forward), fz = XMVectorGetZ(forward);
		const float flat = fx * fx + fy * fy;
		if (!(flat > 0.0025f)) return {};
		const auto scale = XMVectorGetX(XMVector3Length(XMMatrixTranspose(vp).r[0]));
		const float h = std::atan2(fy, fx), e = std::atan2(fz, std::sqrt(flat));
		const bool reset = frame != lastFrame + 1 || third != orbit || !(std::abs(scale - zoom) < 0.005f * scale);
		lastFrame = frame;
		zoom = scale;
		orbit = third;
		const float dh = std::remainder(h - std::exchange(heading, h), XM_2PI);
		const float de = e - std::exchange(elevation, e);
		if (reset) {
			x = y = {};
			return {};
		}
		float yaw = x.Turn(dh, dx, late.x);
		float pitch = y.Turn(de, dy, late.y);
		if (yaw == 0 && pitch == 0) return {};
		// At 2 degrees NGX 310.7 switches to a dithered scatter pass. Keep
		// fast turns on the stable side of that boundary, including diagonals.
		constexpr float limit = XMConvertToRadians(1.95f);
		const float fraction = limit / std::max(limit, std::hypot(yaw, pitch));
		yaw *= fraction;
		pitch *= fraction;

		// Row vectors. Rotate about the optical centre in first person, or the
		// point on the player's vertical axis nearest the view ray in third.
		const auto renderView = Util::ToXMMatrix(view.viewMat);
		const auto cameraToWorld = XMMatrixInverse(nullptr, renderView);
		const auto projection = cameraToWorld * vp;
		auto pivot = cameraToWorld.r[3];
		if (third) {
			const auto* player = RE::PlayerCharacter::GetSingleton();
			if (!player) return {};
			const auto& position = player->data.location;
			const float px = position.x - state->currentPosAdjust.x, py = position.y - state->currentPosAdjust.y;
			const float pz = position.z - state->currentPosAdjust.z;
			const float distance = ((px - XMVectorGetX(pivot)) * fx + (py - XMVectorGetY(pivot)) * fy) / flat;
			pivot = XMVectorSet(px, py, std::clamp(XMVectorGetZ(pivot) + distance * fz, pz, pz + 160.0f), 1);
		}
		const auto rotation = XMMatrixRotationAxis(XMVectorSet(fy, -fx, 0, 0), pitch) * XMMatrixRotationZ(yaw);
		const auto displayView = XMMatrixTranslationFromVector(XMVectorNegate(pivot)) * XMMatrixTranspose(rotation) *
			XMMatrixTranslationFromVector(pivot) * renderView;
		if (XMMatrixIsNaN(displayView) || XMMatrixIsInfinite(displayView) ||
			XMMatrixIsNaN(projection) || XMMatrixIsInfinite(projection)) return {};
		Turn turn{};
		XMStoreFloat4x4(&turn.renderView, renderView);
		XMStoreFloat4x4(&turn.displayView, displayView);
		XMStoreFloat4x4(&turn.projection, projection);
		turn.thirdPerson = third;
		return turn;
	}
}
