#pragma once

#include <atomic>
#include <d3d11_4.h>
#include <d3d12.h>
#include <mutex>
#include <winrt/base.h>

// Wine's shared-fence emulation polls outstanding GPU signals independently.
// It can publish B, then A < B, stranding a later wait for B. Keep both
// timelines private and forward DXVK completions to vkd3d in one direction.
class ProtonFence
{
public:
	~ProtonFence()
	{
		if (wait) UnregisterWaitEx(wait, INVALID_HANDLE_VALUE);
	}

	void Initialize(ID3D11Fence* source, ID3D12Fence* destination)
	{
		producer.copy_from(source);
		consumer.copy_from(destination);
		ready.attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
		winrt::check_bool(ready && RegisterWaitForSingleObject(&wait, ready.get(), Forward, this, INFINITE, WT_EXECUTEDEFAULT));
	}

	HRESULT Publish(UINT64 value)
	{
		if (failed.load()) return DXGI_ERROR_DEVICE_REMOVED;
		return producer->SetEventOnCompletion(value, ready.get());
	}

private:
	static void CALLBACK Forward(void* context, BOOLEAN)
	{
		auto& self = *static_cast<ProtonFence*>(context);
		// Wakeups can coalesce and pool callbacks can run out of order.
		// Sample under the lock, never signal a callback's original value.
		std::lock_guard lock(self.mutex);
		const auto done = self.producer->GetCompletedValue();
		if (done <= self.sent) return;
		if (done == UINT64_MAX || FAILED(self.consumer->Signal(done))) {
			self.failed = true;
		} else {
			self.sent = done;
		}
	}

	winrt::com_ptr<ID3D11Fence> producer;
	winrt::com_ptr<ID3D12Fence> consumer;
	winrt::handle ready;
	HANDLE wait{};
	std::mutex mutex;
	UINT64 sent{};
	std::atomic_bool failed{};
};
