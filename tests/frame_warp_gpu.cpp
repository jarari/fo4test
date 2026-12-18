// Run frame-warp-gpu.exe <absolute directory containing nvngx_latewarp.dll>.
// Uses the same NGX core, descriptor tables, depth resolve and output copy as
// the game. Opposite turns are recorded before either list is submitted.
#include "nr_test_support.h"
#include "../src/FrameWarp.h"
#include <filesystem>
#include <stdexcept>

using namespace DirectX;
using winrt::com_ptr;
#define CHECK(x) do { if (!(x)) throw std::runtime_error(std::format("line {}: {}", __LINE__, #x)); } while (false)

int wmain(int argc, wchar_t** argv)
try {
	if (argc != 2) return 2;
	com_ptr<ID3D12Device> device;
	winrt::check_hresult(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.put())));
	com_ptr<ID3D12CommandQueue> queue;
	const D3D12_COMMAND_QUEUE_DESC q{};
	winrt::check_hresult(device->CreateCommandQueue(&q, IID_PPV_ARGS(queue.put())));
	NVSDK_NGX_FeatureCommonInfo info{};
	const wchar_t* paths[]{ argv[1] };
	info.PathListInfo = { paths, 1 };
	const auto init = NVSDK_NGX_D3D12_Init_with_ProjectID("f8776929-c969-43bd-ac2b-294b4de58aac",
		NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0.0", std::filesystem::current_path().c_str(), device.get(), &info);
	CHECK(!NVSDK_NGX_FAILED(init));

	constexpr UINT width = 640, height = 360;
	const auto gpu = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
	const auto cpu = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_READBACK);
	const auto texture = [&](UINT w, UINT h, DXGI_FORMAT format) {
		com_ptr<ID3D12Resource> resource;
		const auto desc = CD3DX12_RESOURCE_DESC::Tex2D(format, w, h, 1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
		winrt::check_hresult(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(resource.put())));
		return resource;
	};
	com_ptr<ID3D12DescriptorHeap> rtvs;
	const D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 6 };
	winrt::check_hresult(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(rtvs.put())));

	FrameWarp::Backend warp;
	struct Case { float angle; bool scaled, thirdPerson, orbit = false; };
	const Case cases[]{
		{ 0.025f, true, false }, { 0.05f, false, false }, { 0.015f, true, true },
		{ 0.03f, false, true, true }, { 0.03f, true, true, true }
	};
	for (const auto [angle, scaled, thirdPerson, orbit] : cases) {
		FrameWarp::Frame frames[2];
		com_ptr<ID3D12CommandAllocator> allocators[2];
		com_ptr<ID3D12GraphicsCommandList> lists[2];
		com_ptr<ID3D12Resource> colors[2], depths[2], alpha[2], images[2];
		const UINT dw = scaled ? 426 : width, dh = scaled ? 240 : height;
		// Offset the low-resolution alpha pass relative to the resolved
		// display color to exercise the first-person jitter correction.
		const LONG jitter = scaled ? 2 : 0;
		const LONG center = LONG(dw / 2) + jitter;
		CD3DX12_CPU_DESCRIPTOR_HANDLE rtv(rtvs->GetCPUDescriptorHandleForHeapStart());
		for (UINT i = 0; i < 2; ++i) {
			winrt::check_hresult(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocators[i].put())));
			winrt::check_hresult(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[i].get(), nullptr, IID_PPV_ARGS(lists[i].put())));
			auto* list = lists[i].get();
			colors[i] = texture(width, height, DXGI_FORMAT_R8G8B8A8_UNORM);
			depths[i] = texture(dw, dh, DXGI_FORMAT_R32_FLOAT);
			const auto clear = [&](ID3D12Resource* res, float base, float mark, D3D12_RECT rect) {
				device->CreateRenderTargetView(res, nullptr, rtv);
				const float a[]{ base, 0, 0, 1 }, b[]{ mark, 0, 0, 1 };
				list->ClearRenderTargetView(rtv, a, 0, nullptr);
				list->ClearRenderTargetView(rtv, b, 1, &rect);
				if (orbit && !scaled && res == colors[i].get()) {
					// The antialiased fringe shares the background depth.
					const float fringe[]{ 0, 0, 0.5f, 1 };
					const D3D12_RECT sides[]{ { 315, 0, 316, 180 }, { 324, 0, 325, 180 } };
					list->ClearRenderTargetView(rtv, fringe, 2, sides);
				}
				if (res == alpha[i].get()) {
					// Light and tint share a mask. A wide pane permits the
					// gather inside it. A narrow pane blocks both crossings.
					const float tint[]{ 0.5f, 0, 0, 1 };
					const LONG edge = scaled ? 2 : 3;
					const D3D12_RECT panes[]{
						{ center - 48, LONG(dh * 4 / 5), center + 48, LONG(dh * 9 / 10) },
						{ center - edge, LONG(dh * 9 / 10), center + edge, LONG(dh) }
					};
					list->ClearRenderTargetView(rtv, tint, 2, panes);
				}
				rtv.Offset(1, device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV));
				const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(res, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
				list->ResourceBarrier(1, &barrier);
			};
			clear(colors[i].get(), 0.0f, 1.0f, { 316, 0, 324, height });
			if (orbit) {
				// The upper bar is on the orbit axis (view Z = 1). Below it
				// the same color belongs to the moving background.
				const auto half = scaled ? 3 : 4;
				clear(depths[i].get(), 0.99f, 0.9f / 0.999f, { LONG(dw / 2) - half, 0, LONG(dw / 2) + half, LONG(dh / 2) });
			} else {
				clear(depths[i].get(), 0.7f, 0.05f, { 0, 0, LONG(dw), LONG(dh / 2) });
			}
			// A thin first-person alpha draw has only world depth. The next
			// context has no alpha pass and must not reuse this mask.
			if (i == 0) {
				alpha[i] = texture(dw, dh, DXGI_FORMAT_R8_UNORM);
				clear(alpha[i].get(), 0.0f, 1.0f, { center - 4, LONG(dh * 3 / 5), center + 4, LONG(dh * 2 / 3) });
			}
			const auto vp = XMMatrixPerspectiveFovLH(XM_PIDIV2, float(width) / height, 0.1f, 100.0f);
			FrameWarp::Turn turn{};
			XMStoreFloat4x4(&turn.renderView, XMMatrixIdentity());
			const auto rotation = XMMatrixRotationY(i ? angle : -angle);
			XMStoreFloat4x4(&turn.displayView, orbit ?
				XMMatrixTranslation(0, 0, -1) * rotation * XMMatrixTranslation(0, 0, 1) : rotation);
			XMStoreFloat4x4(&turn.projection, vp);
			turn.thirdPerson = thirdPerson;
			const FrameWarp::AlphaMask mask{ alpha[i].get(), { static_cast<float>(jitter), 0.0f } };
			CHECK(warp.Evaluate(device.get(), list, frames[i], colors[i].get(), depths[i].get(), turn, mask));
			const auto buffer = CD3DX12_RESOURCE_DESC::Buffer(width * height * 4);
			winrt::check_hresult(device->CreateCommittedResource(&cpu, D3D12_HEAP_FLAG_NONE, &buffer,
				D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(images[i].put())));
			const D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{ 0, { DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, width * 4 } };
			const CD3DX12_TEXTURE_COPY_LOCATION dest(images[i].get(), fp), src(colors[i].get(), 0);
			list->CopyTextureRegion(&dest, 0, 0, 0, &src, nullptr);
			winrt::check_hresult(list->Close());
		}
		ID3D12CommandList* submit[]{ lists[0].get(), lists[1].get() };
		queue->ExecuteCommandLists(2, submit);
		com_ptr<ID3D12Fence> fence;
		winrt::check_hresult(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.put())));
		winrt::handle event(CreateEventW(nullptr, FALSE, FALSE, nullptr));
		winrt::check_hresult(queue->Signal(fence.get(), 1));
		winrt::check_hresult(fence->SetEventOnCompletion(1, event.get()));
		CHECK(WaitForSingleObject(event.get(), 10000) == WAIT_OBJECT_0 && fence->GetCompletedValue() == 1);
		for (UINT i = 0; i < 2; ++i) {
			void* data = nullptr;
			winrt::check_hresult(images[i]->Map(0, nullptr, &data));
			const auto offset = [&](unsigned y) {
				double sum = 0, weight = 0;
				for (unsigned x = 0; x < width; ++x) {
					const auto* pixel = static_cast<unsigned char*>(data) + 4 * (y * width + x);
					if (orbit && !scaled && y == 90 && (x < 315 || x > 324)) CHECK(pixel[2] == 0);
					const auto red = pixel[0];
					sum += red * (x + 0.5);
					weight += red;
				}
				if (orbit && y == 90) CHECK(weight == 8 * 255);  // No second copy beside the silhouette.
				CHECK(weight > 1000);
				return sum / weight - width / 2;
			};
			const auto nearShift = offset(90), alphaShift = offset(225), worldShift = offset(270);
			const auto inside = offset(305), edge = offset(340);
			images[i]->Unmap(0, nullptr);
			logger::info("depth={}x{} input={} third={} near={:.2f}px alpha={:.2f}px world={:.2f}px pane={:.2f}px edge={:.2f}px",
				dw, dh, i, thirdPerson, nearShift, alphaShift, worldShift, inside, edge);
			const auto shift = (i ? 1 : -1) * angle * height / 2;
			CHECK(std::abs(worldShift - shift) < 1.0);
			CHECK(std::abs(inside - shift) < 1.0);
			CHECK(std::abs(nearShift - (thirdPerson && !orbit ? shift : 0.0f)) < 0.6);
			const auto expected = alpha[i] && !thirdPerson ? 0.0f : shift;
			CHECK(std::abs(alphaShift - expected) < 0.6);
			CHECK(std::abs(edge - expected) < 0.6);
		}
		// An incompatible scene must fail before recording a copy into it.
		// Retiring its resources alone must not retry it on every frame.
		winrt::check_hresult(allocators[0]->Reset());
		winrt::check_hresult(lists[0]->Reset(allocators[0].get(), nullptr));
		CHECK(!warp.Evaluate(device.get(), lists[0].get(), frames[0], depths[0].get(), depths[0].get(), {}));
		winrt::check_hresult(lists[0]->Close());
		CHECK(warp.Failed());
		warp.ResetAfterIdle(false);
		CHECK(warp.Failed());
		warp.ResetAfterIdle();
		CHECK(!warp.Failed());
	}
	NVSDK_NGX_D3D12_Shutdown1(device.get());
	return 0;
} catch (const winrt::hresult_error& e) {
	std::printf("HRESULT 0x%08X\n", static_cast<unsigned>(e.code().value));
	return 1;
} catch (const std::exception& e) {
	std::puts(e.what());
	return 1;
}
