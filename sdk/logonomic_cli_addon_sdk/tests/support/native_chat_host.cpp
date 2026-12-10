// Test-only interactive driver. Uses the real package validator, adapter
// process, host protocol and codecs; it does not emulate provider behavior.
#include <logonomic_cli_addon/host_simulator.h>
#include <logonomic_cli_addon/json_utilities.h>
#include <logonomic_cli_addon/package_source.h>

#include <cstdint>
#include <exception>
#include <iostream>
#include <string>
#include <utility>

int main(int argc, char** argv)
{
    namespace addon = logonomic::cli_addon;
    namespace json = addon::json;
    try {
        if (argc != 3) return 2;
        addon::Simulator_options options;
        options.package_directory = addon::path_from_utf8(argv[1]);
        options.validation.platform_id = argv[2];
        addon::Transcript_recorder recorder;
        addon::Host_simulator host(std::move(options), &recorder);
        addon::Contract_failure failure;
        if (!host.start(&failure)) {
            std::cerr << failure.reason_code << '\n';
            return 1;
        }
        std::cout << "{\"ready\":true}" << std::endl;
        std::string input;
        char byte = 0;
        while (std::cin.get(byte)) {
            if (input.size() >= 1024 * 1024) return 2;
            if (byte != '\n') { input.push_back(byte); continue; }
            const auto request = json::parse(input);
            input.clear();
            if (!request || !request->is_object()) return 2;
            const auto* version = request->find("version");
            if (!version || !version->is_integer() || version->as_integer() < 1 || version->as_integer() > 65535) return 2;
            const auto id = host.invoke({json::text(*request, "capability_id"),
                static_cast<std::uint16_t>(version->as_integer())}, json::text(*request, "operation"),
                json::member(*request, "payload"), 5000);
            const auto outcome = host.wait_outcome(id, 8000);
            if (!outcome) return 1;
            std::cout << addon::serialize_json(json::object({
                {"status", addon::Json_value(addon::host_status_name(outcome->status))},
                {"reason_code", addon::Json_value(outcome->reason_code)}, {"payload", outcome->payload}})) << std::endl;
        }
        int exit_code = -1;
        return host.shutdown(5000, &exit_code) && exit_code == 0 ? 0 : 1;
    }
    catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
