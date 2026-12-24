#include "../../src/translation/cloud-translation/curl-helper.h"

#include <chrono>
#include <iostream>
#include <memory>
#include <thread>

int main(int argc, char **argv)
{
	if (argc != 3)
		return 2;
	const std::string mode = argv[1];
	CurlHelper helper;
	std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(),
								curl_easy_cleanup);
	if (!curl)
		return 2;
	std::atomic<bool> cancelled{mode == "pre-cancelled"};
	std::string response;
	curl_easy_setopt(curl.get(), CURLOPT_URL, argv[2]);
	curl_easy_setopt(curl.get(), CURLOPT_NOPROXY, "*");
	curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, CurlHelper::WriteCallback);
	curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &response);

	const auto started = std::chrono::steady_clock::now();
	std::thread cancel_thread;
	if (mode == "cancel") {
		cancel_thread = std::thread([&cancelled]() {
			std::this_thread::sleep_for(std::chrono::milliseconds(150));
			cancelled.store(true);
		});
	}
	const long timeout_ms = mode == "timeout" ? 250L : mode == "expired" ? 0L : 5000L;
	const CURLcode result = CurlHelper::performControlled(curl.get(), &cancelled, timeout_ms);
	const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - started).count();
	if (cancel_thread.joinable())
		cancel_thread.join();
	std::cout << mode << ": curl=" << result << " elapsed=" << elapsed << " ms\n";
	if (mode == "success")
		return result == CURLE_OK && response == "ok" ? 0 : 1;
	if (mode == "cancel")
		return result == CURLE_ABORTED_BY_CALLBACK && elapsed < 2500 ? 0 : 1;
	if (mode == "pre-cancelled")
		return result == CURLE_ABORTED_BY_CALLBACK && elapsed < 100 ? 0 : 1;
	if (mode == "expired")
		return result == CURLE_OPERATION_TIMEDOUT && elapsed < 100 ? 0 : 1;
	if (mode == "timeout")
		return result == CURLE_OPERATION_TIMEDOUT && elapsed < 1500 ? 0 : 1;
	return 2;
}
