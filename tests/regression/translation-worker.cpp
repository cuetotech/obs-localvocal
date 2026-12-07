#include "../../src/captions/cloud-caption-pipeline.h"
#include "../../src/translation/native-device-policy.h"
#include <iostream>
#include <stdexcept>
using namespace std::chrono_literals;
using Pipeline = localvocal::TranslationCaptionPipeline<int>;
static void check(bool value, const char *message)
{
	if (!value)
		throw std::runtime_error(message);
}
template<class F> static void eventually(F condition)
{
	const auto deadline = Pipeline::Clock::now() + 3s;
	while (!condition()) {
		if (Pipeline::Clock::now() >= deadline)
			throw std::runtime_error("worker test deadline");
		std::this_thread::sleep_for(1ms);
	}
}
static Pipeline::Request completed_request(int id, bool final = true)
{
	Pipeline::Request r{};
	r.context = id;
	r.final = final;
	r.completion_only = true;
	r.translate = [](auto, long) { return std::string("translated"); };
	return r;
}
int main()
{
	try {
		using namespace localvocal;
		NativeDeviceConfig device;
		check(!resolve_native_placement(device, false, 0)->cuda, "legacy CPU default");
		check(!resolve_native_placement(device, true, 0), "no silent CPU fallback");
		check(resolve_native_placement(device, true, 1)->cuda, "legacy CUDA default");
		device.device = NativeDevice::cpu;
		check(!resolve_native_placement(device, true, 0)->cuda, "independent CPU choice");
		device.device = NativeDevice::cuda;
		device.cuda_index = 1;
		check(!resolve_native_placement(device, true, 1), "invalid CUDA ordinal");
		check(resolve_native_placement(device, false, 2)->index == 1, "runtime CUDA ordinal");
		device.device = static_cast<NativeDevice>(42);
		check(!resolve_native_placement(device, false, 2), "invalid device setting");
		std::atomic<bool> entered{false}, release{false}, configured{false};
		Pipeline native, cloud;
		CaptionOptions options;
		options.max_age = 10s;
		options.capacity = 2;
		native.configure(options);
		cloud.configure(options);
		auto slow = completed_request(1);
		slow.translate = [&](auto cancel, long) {
			entered.store(true);
			while (!release.load() && !cancel->load())
				std::this_thread::sleep_for(1ms);
			return std::string("obsolete");
		};
		check(native.submit(std::move(slow)), "slow native submit");
		eventually([&] { return entered.load(); });
		check(native.submit(completed_request(2, false)), "ASR can submit during native inference");
		check(cloud.submit(completed_request(9)), "independent destination submit");
		eventually([&] { return cloud.stats().translated == 1; });
		check(native.stats().translated == 0, "other destination progresses while native blocked");
		native.reset();
		release.store(true);
		check(native.submit(completed_request(3, false)), "new generation partial");
		check(native.submit(completed_request(4)), "new generation final");
		eventually([&] { return native.stats().translated == 2; });
		const auto results = native.take_completed();
		check(results.size() == 2 && results[0].context == 3 && results[1].context == 4,
		      "ordered partial/final, no stale result");
		check(results[0].completion_only && results[1].completion_only && native.stats().ready == 0,
		      "no duplicate presenter delivery");
		native.configure(options, [&] { configured.store(true); });
		auto after = completed_request(5);
		after.translate = [&](auto, long) {
			return configured.load() ? std::string("configured") : std::string{};
		};
		check(native.submit(std::move(after)), "job after lifecycle control");
		eventually([&] { return native.stats().translated == 3; });
		const auto last = native.take_completed();
		check(last.size() == 1 && last[0].text == "configured", "control precedes inference");
		native.stop();
		cloud.stop();
		std::cout << "Native placement and independent translation worker checks passed\n";
		return 0;
	} catch (const std::exception &e) {
		std::cerr << e.what() << '\n';
		return 1;
	}
}
