#pragma once

#include <d3d12.h>
#include <nvsdk_ngx.h>

namespace nvngx
{
	// Borrow Streamline's already initialized core. Feature DLLs are not cores,
	// and an individual feature must never initialize or shut down the device.
	struct D3D12Core
	{
		decltype(&NVSDK_NGX_D3D12_AllocateParameters) allocateParameters_ = nullptr;
		decltype(&NVSDK_NGX_D3D12_DestroyParameters) destroyParameters_ = nullptr;
		decltype(&NVSDK_NGX_D3D12_CreateFeature) createFeature_ = nullptr;
		decltype(&NVSDK_NGX_D3D12_EvaluateFeature) evaluateFeature_ = nullptr;
		decltype(&NVSDK_NGX_D3D12_ReleaseFeature) releaseFeature_ = nullptr;

		HMODULE BindCore()
		{
			for (auto name : { L"_nvngx.dll", L"nvngx.dll" }) {
				const auto core = GetModuleHandleW(name);
				if (!core) continue;
				allocateParameters_ = reinterpret_cast<decltype(allocateParameters_)>(GetProcAddress(core, "NVSDK_NGX_D3D12_AllocateParameters"));
				destroyParameters_ = reinterpret_cast<decltype(destroyParameters_)>(GetProcAddress(core, "NVSDK_NGX_D3D12_DestroyParameters"));
				createFeature_ = reinterpret_cast<decltype(createFeature_)>(GetProcAddress(core, "NVSDK_NGX_D3D12_CreateFeature"));
				evaluateFeature_ = reinterpret_cast<decltype(evaluateFeature_)>(GetProcAddress(core, "NVSDK_NGX_D3D12_EvaluateFeature"));
				releaseFeature_ = reinterpret_cast<decltype(releaseFeature_)>(GetProcAddress(core, "NVSDK_NGX_D3D12_ReleaseFeature"));
				if (allocateParameters_ && destroyParameters_ && createFeature_ && evaluateFeature_ && releaseFeature_) return core;
			}
			*this = {};
			return nullptr;
		}
	};
}
