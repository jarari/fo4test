#include "FrameWarp.h"

#include <d3dcompiler.h>
#include <format>
#include <stdexcept>

namespace FrameWarp
{
	namespace
	{
		struct ResolveConstants
		{
			DirectX::XMFLOAT4X4 forward, reverse;
			UINT thirdPerson;
			UINT hasAlpha;
			DirectX::XMFLOAT2 sampleOffset;
		};

		// Latewarp samples depth in display pixels even when a smaller subrect is
		// supplied. Resolve the current SR guide and the near-field mask together.
		constexpr char kResolve[] = R"(
Texture2D<float> Source : register(t0);
Texture2D<float> FirstPersonAlpha : register(t1);
SamplerState ClampSampler : register(s0);
RWTexture2D<float> Depth : register(u0);
RWTexture2D<unorm float> Mask : register(u1);
cbuffer Constants : register(b0) {
	row_major float4x4 forward, reverse;
	uint thirdPerson;
	uint hasAlpha;
	float2 sampleOffset;
};

// A centered 4x4 footprint covers thin, temporally reconstructed edges
// without a separate dilation pass. Clamp depth reads at the screen edge.
float neighborhood(Texture2D<float> tex, float2 uv, bool nearestDepth) {
	float4 a = tex.GatherRed(ClampSampler, uv, int2(-1, -1));
	float4 b = tex.GatherRed(ClampSampler, uv, int2( 1, -1));
	float4 c = tex.GatherRed(ClampSampler, uv, int2(-1,  1));
	float4 d = tex.GatherRed(ClampSampler, uv, int2( 1,  1));
	if (nearestDepth) {
		float4 v = min(min(a,b), min(c,d));
		return min(min(v.x,v.y), min(v.z,v.w));
	}
	float4 v = max(max(a,b), max(c,d));
	return max(max(v.x,v.y), max(v.z,v.w));
}
bool onGlass(float4 clip, uint2 size) {
	float2 uv = clip.xy / clip.w * float2(0.5, -0.5) + 0.5;
	return FirstPersonAlpha.Load(int3(int2(uv * size + sampleOffset), 0)) > 0;
}

float2 sourcePixel(float4 clip, uint2 dst) {
	return (clip.xy / clip.w * float2(0.5, -0.5) + 0.5) * dst;
}
float depthAtPixel(float2 pixel, uint2 src, uint2 dst) {
	// Match the runtime's point lookup after the display-resolution resolve.
	return Source.Load(int3(uint2((floor(pixel) + 0.5) / dst * src), 0));
}
// An orbit translates the camera. Using the destination's original depth
// for the inverse gather can sample the foreground again on the far side
// of its silhouette. Retry with the depth at the proposed source pixel.
float orbitDepth(float2 uv, float z, uint2 src, uint2 dst) {
	float4 clip = mul(float4(uv * float2(2, -2) + float2(-1, 1), z, 1), reverse);
	float2 p = sourcePixel(clip, dst);
	if (!(clip.w > 0 && all(p >= 0) && all(p < dst))) return z;

	float other = depthAtPixel(p, src, dst);
	float4 retry = clip + (other - z) * reverse[2];
	float2 q = sourcePixel(retry, dst);
	if (!(retry.w > 0 && all(q >= 0) && all(q < dst))) return z;
	// Resolve surface conflicts larger than one display pixel.
	[branch] if (any(abs(q - p) > 1.0)) {
		float next = depthAtPixel(q, src, dst);
		// Accept the retry if its depth better matches the second estimate.
		// On oscillation, prefer the nearest layer to avoid a second copy.
		return abs(next - other) < abs(next - z) ? next : min(z, min(other, next));
	}

	// A background tap can still contain antialiased foreground color.
	// Convert one display pixel to a depth step using the gather derivative.
	// For a layer separation over four pixels, step away from the edge
	// only if the opposite neighbor agrees with the background depth.
	float2 dz = (reverse[2].xy - clip.xy / clip.w * reverse[2].w) * float2(0.5, -0.5) * dst / clip.w;
	float stepZ = rcp(max(1, max(abs(dz.x), abs(dz.y))));
	float2 axis = dz * stepZ;
	float after = depthAtPixel(clamp(p + axis, 0, dst - 1), src, dst);
	float before = depthAtPixel(clamp(p - axis, 0, dst - 1), src, dst);
	float edge = min(z, other) - 4 * stepZ;
	if (after < edge && abs(before - other) < stepZ) return z - stepZ;
	if (before < edge && abs(after - other) < stepZ) return min(1, z + stepZ);
	return z;
}
[numthreads(8, 8, 1)]
void main(uint3 p : SV_DispatchThreadID) {
	uint2 src, dst;
	Source.GetDimensions(src.x, src.y);
	Depth.GetDimensions(dst.x, dst.y);
	if (any(p.xy >= dst)) return;
	float2 uv = (p.xy + 0.5) / dst;
	float z = Source.Load(int3(uint2(uv * src), 0));
	if (thirdPerson) {
		Depth[p.xy] = orbitDepth(uv, z, src, dst);
		Mask[p.xy] = 0;
		return;
	}
	Depth[p.xy] = z;
	const float nearLimit = 0.1;
	bool fixedPixel = z < nearLimit;
	if (hasAlpha) {
		// Alpha draws leave world depth behind. Align their coverage with
		// the reconstructed color without altering the depth fed to NGX.
		uint2 size;
		FirstPersonAlpha.GetDimensions(size.x, size.y);
		float2 sampleUV = uv + sampleOffset / size;
		float coverage = neighborhood(FirstPersonAlpha, sampleUV, false);
		fixedPixel = fixedPixel || neighborhood(Source, sampleUV, true) < nearLimit;
		// The runtime checks both ends of a gather. Protect tinted edges
		// crossing the pane, but let the world move inside it.
		if (coverage > 0) {
			float4 clip = float4(uv * float2(2,-2) + float2(-1,1), 1, 1);
			fixedPixel = fixedPixel || coverage > 0.75 || !onGlass(mul(clip, forward), size) || !onGlass(mul(clip, reverse), size);
		}
	}
	Mask[p.xy] = fixedPixel ? 1 : 0;
})";

		void Check(NVSDK_NGX_Result result, const char* operation)
		{
			if (NVSDK_NGX_FAILED(result)) {
				throw std::runtime_error(std::format("{} returned 0x{:08X}", operation, static_cast<unsigned>(result)));
			}
		}
	}

	void Backend::Create(ID3D12Device* device, ID3D12GraphicsCommandList* list, const D3D12_RESOURCE_DESC& desc)
	{
		if (!BindCore()) throw std::runtime_error("NGX core is unavailable");
		const auto width = static_cast<UINT>(desc.Width);
		const auto height = desc.Height;
		CD3DX12_DESCRIPTOR_RANGE ranges[2];
		ranges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0);
		ranges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0);
		CD3DX12_ROOT_PARAMETER params[2];
		params[0].InitAsDescriptorTable(2, ranges);
		params[1].InitAsConstants(sizeof(ResolveConstants) / sizeof(UINT), 0);
		const CD3DX12_STATIC_SAMPLER_DESC sampler(0, D3D12_FILTER_MIN_MAG_MIP_POINT,
			D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
		const CD3DX12_ROOT_SIGNATURE_DESC signature(2, params, 1, &sampler);
		winrt::com_ptr<ID3DBlob> blob, shader;
		winrt::check_hresult(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), nullptr));
		winrt::check_hresult(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(root.put())));
		winrt::check_hresult(D3DCompile(kResolve, sizeof(kResolve) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0",
			D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, shader.put(), nullptr));
		D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
		pso.pRootSignature = root.get();
		pso.CS = { shader->GetBufferPointer(), shader->GetBufferSize() };
		winrt::check_hresult(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(pipeline.put())));

		const auto makeTexture = [&](auto& texture, DXGI_FORMAT format) {
			const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_DEFAULT);
			const auto resource = CD3DX12_RESOURCE_DESC::Tex2D(format, width, height, 1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
			winrt::check_hresult(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &resource,
				D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(texture.put())));
		};
		makeTexture(depth, DXGI_FORMAT_R32_FLOAT);
		makeTexture(mask, DXGI_FORMAT_R8_UNORM);
		makeTexture(output, desc.Format);
		Check(allocateParameters_(&parameters), "AllocateParameters");
		if (!parameters) throw std::runtime_error("NGX returned no Latewarp parameters");
		parameters->Set("Latewarp.Output.Width", width);
		parameters->Set("Latewarp.Output.Height", height);
		Check(createFeature_(list, NVSDK_NGX_Feature_Reserved15, parameters, &feature), "CreateFeature(15)");
		if (!feature) throw std::runtime_error("NGX returned no Latewarp handle");

		for (auto key : { "Latewarp.HudlessColor", "Latewarp.Depth", "Latewarp.NoWarpMask", "Latewarp.Output" }) {
			parameters->Set(std::format("{}.Subrect.Base.X", key).c_str(), 0u);
			parameters->Set(std::format("{}.Subrect.Base.Y", key).c_str(), 0u);
			parameters->Set(std::format("{}.Subrect.Width", key).c_str(), width);
			parameters->Set(std::format("{}.Subrect.Height", key).c_str(), height);
		}
		parameters->Set("Latewarp.DepthInverted", 0u);
		parameters->Set("Latewarp.EvalFlags", 0u);
		parameters->Set("Latewarp.IsRenderedFrame", 0u);
		parameters->Set("Depth", depth.get());
		parameters->Set("Latewarp.NoWarpMask", mask.get());
		parameters->Set("Output", output.get());
		logger::info("[Reflex 2] NGX Latewarp created {}x{} format={}", width, height, static_cast<unsigned>(desc.Format));
	}

	void Backend::PrepareDepth(ID3D12Device* device, ID3D12GraphicsCommandList* list, Frame& frame,
		ID3D12Resource* source, const Turn& turn, AlphaMask alpha)
	{
		if (!frame.views) {
			const D3D12_DESCRIPTOR_HEAP_DESC heap{
				D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
			winrt::check_hresult(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(frame.views.put())));
		}
		const auto stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		CD3DX12_CPU_DESCRIPTOR_HANDLE view(frame.views->GetCPUDescriptorHandleForHeapStart());
		device->CreateShaderResourceView(source, nullptr, view);
		D3D12_SHADER_RESOURCE_VIEW_DESC alphaView{};
		alphaView.Format = DXGI_FORMAT_R8_UNORM;
		alphaView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		alphaView.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		alphaView.Texture2D.MipLevels = 1;
		device->CreateShaderResourceView(alpha.texture, &alphaView, view.Offset(1, stride));
		device->CreateUnorderedAccessView(depth.get(), nullptr, nullptr, view.Offset(1, stride));
		device->CreateUnorderedAccessView(mask.get(), nullptr, nullptr, view.Offset(1, stride));
		auto* heap = frame.views.get();
		list->SetDescriptorHeaps(1, &heap);
		list->SetComputeRootSignature(root.get());
		list->SetPipelineState(pipeline.get());
		list->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
		ResolveConstants constants{};
		constants.thirdPerson = turn.thirdPerson;
		if (turn.thirdPerson || alpha.texture) {
			using namespace DirectX;
			auto a = XMLoadFloat4x4(&turn.renderView);
			auto b = XMLoadFloat4x4(&turn.displayView);
			// First person rotates about the eye. The third-person orbit
			// needs the full translation to match the runtime's gather.
			if (!turn.thirdPerson) a.r[3] = b.r[3] = g_XMIdentityR3;
			const auto projection = XMLoadFloat4x4(&turn.projection);
			a = a * projection;
			b = b * projection;
			XMStoreFloat4x4(&constants.reverse, XMMatrixInverse(nullptr, b) * a);
			if (alpha.texture) {
				XMStoreFloat4x4(&constants.forward, XMMatrixInverse(nullptr, a) * b);
				constants.hasAlpha = 1;
				constants.sampleOffset = alpha.sampleOffset;
			}
		}
		list->SetComputeRoot32BitConstants(1, sizeof(constants) / sizeof(UINT), &constants, 0);
		const auto size = depth->GetDesc();
		constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		D3D12_RESOURCE_BARRIER barriers[2]{ CD3DX12_RESOURCE_BARRIER::Transition(source, D3D12_RESOURCE_STATE_COMMON, read) };
		const UINT count = alpha.texture ? 2 : 1;
		if (alpha.texture) barriers[1] = CD3DX12_RESOURCE_BARRIER::Transition(alpha.texture, D3D12_RESOURCE_STATE_COMMON, read);
		list->ResourceBarrier(count, barriers);
		list->Dispatch((static_cast<UINT>(size.Width) + 7) / 8, (size.Height + 7) / 8, 1);
		for (UINT i = 0; i < count; ++i) std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
		list->ResourceBarrier(count, barriers);
	}

	bool Backend::Evaluate(ID3D12Device* device, ID3D12GraphicsCommandList* list, Frame& frame,
		ID3D12Resource* scene, ID3D12Resource* sourceDepth, const Turn& turn, AlphaMask alpha)
	{
		if (Failed() || !scene || !sourceDepth) return false;
		try {
			const auto desc = scene->GetDesc();
			if (!feature) Create(device, list, desc);
			const auto target = output->GetDesc();
			if (desc.Width != target.Width || desc.Height != target.Height || desc.Format != target.Format)
				throw std::runtime_error("Latewarp scene size or format changed without a resize");
			// The runtime copies these during evaluation. Four view/projection
			// pointers let it choose a single gather for small turns. The GPU
			// MatrixBuffer path always scatters and dithers around the mask.
			auto camera = turn;
			parameters->Set("Latewarp.HudlessColor", scene);
			parameters->Set("Latewarp.PrevRenderedWorldToViewMatrix", &camera.renderView);
			parameters->Set("Latewarp.WorldToViewMatrix", &camera.displayView);
			parameters->Set("Latewarp.PrevRenderedViewToClipMatrix", &camera.projection);
			parameters->Set("Latewarp.ViewToClipMatrix", &camera.projection);
			parameters->Set("Latewarp.FrameID", ++frameID);
			PrepareDepth(device, list, frame, sourceDepth, turn, turn.thirdPerson ? AlphaMask{} : alpha);

			constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
			constexpr auto write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
			D3D12_RESOURCE_BARRIER inputs[] = {
				CD3DX12_RESOURCE_BARRIER::Transition(scene, D3D12_RESOURCE_STATE_COMMON, read),
				CD3DX12_RESOURCE_BARRIER::Transition(depth.get(), write, read),
				CD3DX12_RESOURCE_BARRIER::Transition(mask.get(), write, read)
			};
			list->ResourceBarrier(3, inputs);
			const auto result = evaluateFeature_(list, feature, parameters, nullptr);
			for (auto& b : inputs) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
			if (!NVSDK_NGX_FAILED(result)) inputs[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
			list->ResourceBarrier(3, inputs);
			Check(result, "EvaluateFeature(15)");

			// Commit only a successful warp to the existing shared scene.
			// Both presenters consume it before the engine blends its HUD.
			auto copy = CD3DX12_RESOURCE_BARRIER::Transition(output.get(), write, D3D12_RESOURCE_STATE_COPY_SOURCE);
			list->ResourceBarrier(1, &copy);
			list->CopyResource(scene, output.get());
			D3D12_RESOURCE_BARRIER restore[] = {
				CD3DX12_RESOURCE_BARRIER::Transition(output.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, write),
				CD3DX12_RESOURCE_BARRIER::Transition(scene, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON)
			};
			list->ResourceBarrier(2, restore);
			if (frameID == 1) logger::info("[Reflex 2] Frame Warp evaluated with current depth and late mouse input");
			return true;
		} catch (const winrt::hresult_error& e) {
			logger::warn("[Reflex 2] D3D12 error 0x{:08X}. Keeping the original scene", static_cast<unsigned>(e.code().value));
		} catch (const std::exception& e) {
			logger::warn("[Reflex 2] {}. Keeping the original scene and latency settings", e.what());
		}
		Disable();
		return false;
	}

	void Backend::ResetAfterIdle(bool allowRetry)
	{
		if (feature) releaseFeature_(std::exchange(feature, nullptr));
		if (parameters) destroyParameters_(std::exchange(parameters, nullptr));
		frameID = 0;
		root = nullptr;
		pipeline = nullptr;
		depth = mask = output = nullptr;
		if (allowRetry) failed = false;
	}
}
