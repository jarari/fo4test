#pragma once

#include <d3d12.h>
#include <unordered_map>
#include <winrt/base.h>

// Runs on the SR command list, between DLSS and any downstream NR or sharpening.
// Only the resolved color is writable. History is private to this queue.
class DLSSDisocclusion
{
public:
	struct Frame
	{
		ID3D12Resource* color;
		ID3D12Resource* motion;
		ID3D12Resource* depth;
		ID3D12Resource* output;
		UINT number;
		float jitterX, jitterY;
		bool reset;
	};

	bool Apply(ID3D12Device* device, ID3D12GraphicsCommandList* list, const Frame& frame);

private:
	void Prepare(ID3D12Device* device);

	using Texture = winrt::com_ptr<ID3D12Resource>;
	winrt::com_ptr<ID3D12RootSignature> root;
	winrt::com_ptr<ID3D12PipelineState> pipeline;
	Texture previous, current;
	// WaitForFrameSlot orders GPU writes. Only AcquireCommandContext waits
	// for the CPU to be able to rewrite descriptors and release old resources.
	struct Bindings
	{
		winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
		Texture retired;
	};
	std::unordered_map<ID3D12GraphicsCommandList*, Bindings> commands;
	DXGI_FORMAT format{ DXGI_FORMAT_UNKNOWN };
	UINT lastFrame{}, lastWidth{}, lastHeight{};
	float previousX{}, previousY{};
	bool unavailable{};
};
