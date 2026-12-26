#pragma once
// Headless Direct3D 11 device for offline rendering (tree views now, impostors later).
// D3D types stay behind Impl (GpuImpl.h), so users of the render module only see
// plain images.
#include <cstdint>
#include <memory>
#include <string>

namespace lodlite::render {

class Gpu {
public:
	struct Impl;
	// High-performance discrete hardware adapter first, then other hardware adapters, then WARP.
	// Throws when no device can be created.
	static std::unique_ptr<Gpu> create();
	~Gpu();
	Gpu(const Gpu&) = delete;
	Gpu& operator=(const Gpu&) = delete;

	const std::string& adapterName() const;
	uint64_t dedicatedVramMB() const;
	bool isSoftware() const;
	Impl& impl() { return *impl_; }

private:
	explicit Gpu(std::unique_ptr<Impl> impl);
	std::unique_ptr<Impl> impl_;
};

}
