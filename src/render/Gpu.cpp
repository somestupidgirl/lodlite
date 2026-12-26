#include "GpuImpl.h"

#include <dxgi1_6.h>

#include <algorithm>
#include <vector>

namespace lodlite::render {

namespace {
	std::string narrow(const wchar_t* w)
	{
		std::string s;
		for (; *w; ++w)
			s += *w < 128 ? static_cast<char>(*w) : '?';
		return s;
	}
}

Gpu::Gpu(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Gpu::~Gpu() = default;

const std::string& Gpu::adapterName() const { return impl_->adapter; }
uint64_t Gpu::dedicatedVramMB() const { return impl_->dedicatedVramMB; }
bool Gpu::isSoftware() const { return impl_->isSoftware; }

std::unique_ptr<Gpu> Gpu::create()
{
	auto impl = std::make_unique<Impl>();
	const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
	HRESULT hr = E_FAIL;

	auto tryAdapter = [&](IDXGIAdapter1* adapter) -> bool {
		DXGI_ADAPTER_DESC1 desc{};
		if (FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
			return false;
		hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, 2, D3D11_SDK_VERSION,
			&impl->device, nullptr, &impl->context);
		if (SUCCEEDED(hr)) {
			impl->adapter = narrow(desc.Description);
			impl->dedicatedVramMB = desc.DedicatedVideoMemory / (1024ull * 1024ull);
			impl->isSoftware = false;
			return true;
		}
		return false;
	};

	// 1. Prefer high-performance discrete GPU via DXGI 1.6 (avoids iGPU WDDM TDR on dual-GPU systems).
	ComPtr<IDXGIFactory1> factory;
	if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
		ComPtr<IDXGIFactory6> factory6;
		if (SUCCEEDED(factory.As(&factory6))) {
			for (UINT i = 0; !impl->device; ++i) {
				ComPtr<IDXGIAdapter1> adapter;
				if (factory6->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)) == DXGI_ERROR_NOT_FOUND)
					break;
				if (adapter && tryAdapter(adapter.Get()))
					break;
			}
		}
		// 2. Fallback on systems without IDXGIFactory6: try hardware adapters by dedicated VRAM descending.
		if (!impl->device) {
			struct Candidate {
				ComPtr<IDXGIAdapter1> adapter;
				SIZE_T vram = 0;
			};
			std::vector<Candidate> list;
			for (UINT i = 0;; ++i) {
				ComPtr<IDXGIAdapter1> adapter;
				if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND)
					break;
				DXGI_ADAPTER_DESC1 desc{};
				if (adapter && SUCCEEDED(adapter->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
					list.push_back({std::move(adapter), desc.DedicatedVideoMemory});
			}
			std::ranges::stable_sort(list, [](const Candidate& a, const Candidate& b) { return a.vram > b.vram; });
			for (auto& c : list)
				if (tryAdapter(c.adapter.Get()))
					break;
		}
	}

	// 3. Final fallback: default hardware adapter, then software WARP.
	if (!impl->device) {
		for (auto type : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
			hr = D3D11CreateDevice(nullptr, type, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &impl->device, nullptr, &impl->context);
			if (SUCCEEDED(hr)) {
				impl->isSoftware = (type == D3D_DRIVER_TYPE_WARP);
				break;
			}
		}
		check(hr, "D3D11CreateDevice");
		ComPtr<IDXGIDevice> dxgi;
		ComPtr<IDXGIAdapter> adapter;
		DXGI_ADAPTER_DESC desc{};
		if (SUCCEEDED(impl->device.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&desc))) {
			impl->adapter = narrow(desc.Description);
			impl->dedicatedVramMB = desc.DedicatedVideoMemory / (1024ull * 1024ull);
		}
	}

	return std::unique_ptr<Gpu>(new Gpu(std::move(impl)));
}

}
