#pragma once
// Private to the render module: the D3D objects behind Gpu.
#include "Gpu.h"

#include <d3d11.h>
#include <atomic>
#include <cstdint>
#include <stdexcept>
#include <format>
#include <mutex>
#include <wrl/client.h>

namespace lodlite::render {

using Microsoft::WRL::ComPtr;

struct Gpu::Impl {
	ComPtr<ID3D11Device> device;
	ComPtr<ID3D11DeviceContext> context;
	// The immediate context is not thread-safe: held for GPU work that may run from several threads
	// (saveDds' BC7 compress). ViewBaker uses the context from one thread only.
	std::mutex contextMutex;
	std::string adapter;
	uint64_t dedicatedVramMB = 0;
	bool isSoftware = false;
	std::atomic<bool> gpuCompressFailed{false};
};

inline void check(HRESULT hr, const char* what)
{
	if (FAILED(hr))
		throw std::runtime_error(std::format("{} failed (0x{:08X})", what, static_cast<uint32_t>(hr)));
}

}
