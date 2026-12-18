#pragma once

#include "nvngx_d3d12.h"

#include <DirectXMath.h>
#include <atomic>
#include <optional>
#include <winrt/base.h>

namespace FrameWarp
{
	inline constexpr bool Selected(unsigned mode) { return mode == 3 || mode == 4; }

	struct Turn
	{
		DirectX::XMFLOAT4X4 renderView;
		DirectX::XMFLOAT4X4 displayView;
		DirectX::XMFLOAT4X4 projection;
		bool thirdPerson;
	};

	void RegisterInput();
	std::optional<Turn> Sample(HWND window, uint32_t frame);

	// Owned by a fenced command context, never overwritten while in flight.
	struct Frame
	{
		winrt::com_ptr<ID3D12DescriptorHeap> views;
	};

	struct AlphaMask
	{
		ID3D12Resource* texture{};
		DirectX::XMFLOAT2 sampleOffset{};
	};

	class Backend : private nvngx::D3D12Core
	{
	public:
		bool Evaluate(ID3D12Device* device, ID3D12GraphicsCommandList* list, Frame& frame,
			ID3D12Resource* scene, ID3D12Resource* depth, const Turn& turn, AlphaMask alpha = {});
		bool Failed() const { return failed.load(std::memory_order_relaxed); }
		void Disable() { failed = true; }
		void ResetAfterIdle(bool allowRetry = true);

	private:
		void Create(ID3D12Device* device, ID3D12GraphicsCommandList* list, const D3D12_RESOURCE_DESC& desc);
		void PrepareDepth(ID3D12Device* device, ID3D12GraphicsCommandList* list, Frame& frame,
			ID3D12Resource* source, const Turn& turn, AlphaMask alpha);

		// All GPU-only scratch is reused in order on the same direct queue.
		winrt::com_ptr<ID3D12Resource> depth, mask, output;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;
		NVSDK_NGX_Handle* feature{};
		NVSDK_NGX_Parameter* parameters{};
		unsigned frameID{};
		std::atomic_bool failed{};
	};
}
