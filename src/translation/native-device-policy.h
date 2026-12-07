#pragma once
#include <optional>

namespace localvocal {
enum class NativeDevice : int { build_default = -1, cpu = 0, cuda = 1 };
struct NativeDeviceConfig {
	NativeDevice device = NativeDevice::build_default;
	int cuda_index = 0;
	int cpu_threads = 0;
	bool operator==(const NativeDeviceConfig &other) const noexcept
	{
		return device == other.device && cuda_index == other.cuda_index &&
		       cpu_threads == other.cpu_threads;
	}
};
struct NativePlacement { bool cuda; int index; };
inline bool native_cuda_requested(NativeDevice device, bool build_cuda) noexcept
{
	return device == NativeDevice::cuda || (device == NativeDevice::build_default && build_cuda);
}
inline std::optional<NativePlacement> resolve_native_placement(
	const NativeDeviceConfig &config, bool build_cuda, int cuda_count) noexcept
{
	if (config.device != NativeDevice::build_default && config.device != NativeDevice::cpu &&
	    config.device != NativeDevice::cuda)
		return {};
	if (config.cpu_threads < 0 || config.cpu_threads > 64 || config.cuda_index < 0)
		return {};
	if (!native_cuda_requested(config.device, build_cuda))
		return NativePlacement{false, 0};
	if (config.cuda_index >= cuda_count)
		return {};
	return NativePlacement{true, config.cuda_index};
}
} // namespace localvocal
