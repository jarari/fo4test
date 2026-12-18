#include "DLSSDisocclusion.h"

#include <d3dcompiler.h>
#include <stdexcept>
#include <utility>

namespace
{
	struct Constants
	{
		float jitterX, jitterY, previousX, previousY;
		UINT valid;
	};

	constexpr UINT kViewCount = 6;
}

void DLSSDisocclusion::Prepare(ID3D12Device* device)
{
	winrt::com_ptr<ID3DBlob> shader, errors;
	const auto result = D3DCompileFromFile(L"Data/F4SE/Plugins/FrameGeneration/DLSSDisocclusionCS.hlsl",
		nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, shader.put(), errors.put());
	if (FAILED(result) && errors) {
		throw std::runtime_error(static_cast<const char*>(errors->GetBufferPointer()));
	}
	winrt::check_hresult(result);

	CD3DX12_DESCRIPTOR_RANGE ranges[2];
	ranges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0);
	ranges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0);
	CD3DX12_ROOT_PARAMETER params[2];
	params[0].InitAsDescriptorTable(2, ranges);
	params[1].InitAsConstants(sizeof(Constants) / sizeof(UINT), 0);
	const CD3DX12_ROOT_SIGNATURE_DESC desc(2, params);
	winrt::com_ptr<ID3DBlob> signature;
	winrt::check_hresult(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, signature.put(), nullptr));
	winrt::check_hresult(device->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(), IID_PPV_ARGS(root.put())));
	D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
	pso.pRootSignature = root.get();
	pso.CS = { shader->GetBufferPointer(), shader->GetBufferSize() };
	winrt::check_hresult(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(pipeline.put())));
}

bool DLSSDisocclusion::Apply(ID3D12Device* device, ID3D12GraphicsCommandList* list, const Frame& f)
try
{
	if (unavailable || (previous && f.number == lastFrame)) return false;

	const auto depth = f.depth->GetDesc();
	const auto output = f.output->GetDesc();
	const auto w = static_cast<UINT>(depth.Width);
	const auto h = depth.Height;
	if (format != output.Format) {
		D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ output.Format };
		winrt::check_hresult(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)));
		constexpr auto required = D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;
		if ((support.Support2 & required) != required || !(output.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
			throw std::runtime_error("DLSS output does not support typed UAV load/store");
		}
		format = output.Format;
	}
	if (!pipeline) Prepare(device);

	// The swapchain owns a fixed pool of fenced command lists. SR runs once
	// per list. The CPU can be several frames ahead of the backbuffer index.
	auto& bindings = commands[list];
	if (!bindings.descriptors) {
		const D3D12_DESCRIPTOR_HEAP_DESC desc{
			D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViewCount, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		winrt::check_hresult(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(bindings.descriptors.put())));
	}
	bindings.retired = nullptr;
	if (!current || current->GetDesc().Width != w || current->GetDesc().Height != h) {
		bindings.retired = std::move(current);
		const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_DEFAULT);
		const auto desc = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_UINT, w, h, 1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		winrt::check_hresult(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(current.put())));
	}
	const bool valid = previous && !f.reset && f.number == lastFrame + 1 &&
		previous->GetDesc().Width == w && previous->GetDesc().Height == h &&
		lastWidth == output.Width && lastHeight == output.Height;

	const auto stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	auto* heap = bindings.descriptors.get();
	CD3DX12_CPU_DESCRIPTOR_HANDLE cpu(heap->GetCPUDescriptorHandleForHeapStart());
	device->CreateShaderResourceView(f.motion, nullptr, cpu);
	device->CreateShaderResourceView(f.depth, nullptr, cpu.Offset(1, stride));
	D3D12_SHADER_RESOURCE_VIEW_DESC history{};
	history.Format = DXGI_FORMAT_R32_UINT;
	history.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	history.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	history.Texture2D.MipLevels = 1;
	device->CreateShaderResourceView(valid ? previous.get() : nullptr, &history, cpu.Offset(1, stride));
	device->CreateShaderResourceView(f.color, nullptr, cpu.Offset(1, stride));
	device->CreateUnorderedAccessView(f.output, nullptr, nullptr, cpu.Offset(1, stride));
	device->CreateUnorderedAccessView(current.get(), nullptr, nullptr, cpu.Offset(1, stride));

	D3D12_RESOURCE_BARRIER barriers[kViewCount];
	UINT count = 0;
	const auto transition = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES state) {
		barriers[count++] = CD3DX12_RESOURCE_BARRIER::Transition(resource, D3D12_RESOURCE_STATE_COMMON, state);
	};
	transition(f.motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	transition(f.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	if (valid) transition(previous.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	transition(f.color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	transition(f.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	transition(current.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	list->ResourceBarrier(count, barriers);
	list->SetDescriptorHeaps(1, &heap);
	list->SetComputeRootSignature(root.get());
	list->SetPipelineState(pipeline.get());
	list->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
	const Constants constants{ f.jitterX, f.jitterY, previousX, previousY, valid };
	list->SetComputeRoot32BitConstants(1, sizeof(constants) / sizeof(UINT), &constants, 0);
	list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
	for (UINT i = 0; i < count; ++i) {
		std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
	}
	list->ResourceBarrier(count, barriers);
	std::swap(previous, current);
	previousX = f.jitterX;
	previousY = f.jitterY;
	lastFrame = f.number;
	lastWidth = static_cast<UINT>(output.Width);
	lastHeight = output.Height;
	return true;
}
catch (const winrt::hresult_error& e) {
	unavailable = true;
	logger::warn("[DLSS] Disocclusion correction unavailable (HRESULT {:#x}), keeping resolved color", static_cast<UINT>(e.code().value));
	return false;
}
catch (const std::exception& e) {
	unavailable = true;
	logger::warn("[DLSS] Disocclusion correction unavailable, keeping resolved color: {}", e.what());
	return false;
}
