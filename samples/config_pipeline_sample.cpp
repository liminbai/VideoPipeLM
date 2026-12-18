#include <iostream>
#include <sstream>
#include <string>

#include "../nodes/vp_pipeline_runner.h"
#include "../utils/logger/vp_logger.h"
#include "../utils/vp_utils.h"

/*
* ## config_pipeline_sample ##
* build and run a pipeline from a json configuration file,
* so pipelines can be configured visually or by hand and take effect after start.
*
* usage:
*   ./config_pipeline_sample [config_path]
*   default config path: ./configs/example_pipeline.json
*
* interactive commands (type and press enter):
*   update <node_id> <key> <value>   runtime parameter update, e.g.
*                                    update src_0 frame_interval_ms 2000
*   reload <config_path>             validate and load a new config, then restart
*   press enter (empty line)         quit
*/

int main(int argc, char** argv) {
    VP_SET_LOG_INCLUDE_CODE_LOCATION(false);
    VP_SET_LOG_INCLUDE_THREAD_ID(false);
    VP_LOGGER_INIT();

    std::string config_path = (argc > 1) ? argv[1] : "./configs/example_pipeline.json";

    vp_nodes::vp_pipeline_runner runner;
    std::string error;
    if (!runner.load_config_from_file(config_path, error)) {
        VP_WARN(vp_utils::string_format("load config failed: %s", error.c_str()));
        return -1;
    }

    if (!runner.start(error)) {
        VP_WARN(vp_utils::string_format("start pipeline failed: %s", error.c_str()));
        return -1;
    }
    VP_INFO(vp_utils::string_format("[sample] pipeline '%s' started, type 'help' for commands.", runner.get_pipeline_name().c_str()));

    std::string line;
    while (std::getline(std::cin, line)) {
        std::istringstream iss(line);
        std::string command;
        iss >> command;
        if (command.empty()) {
            // empty line: quit
            break;
        }
        if (command == "update") {
            std::string node_id, key, value_str;
            if (!(iss >> node_id >> key >> value_str)) {
                VP_WARN("[sample] usage: update <node_id> <key> <value>");
                continue;
            }
            // parse the value as json so numbers/bools/strings all work.
            nlohmann::json value;
            try {
                value = nlohmann::json::parse(value_str);
            } catch (const std::exception&) {
                value = value_str;
            }
            if (runner.update_node_param(node_id, key, value, error)) {
                VP_INFO(vp_utils::string_format("[sample] updated %s.%s", node_id.c_str(), key.c_str()));
            } else {
                VP_WARN(vp_utils::string_format("[sample] update failed: %s", error.c_str()));
            }
        } else if (command == "reload") {
            std::string new_config_path;
            iss >> new_config_path;
            if (new_config_path.empty()) {
                new_config_path = config_path;
            }
            if (runner.reload_from_file(new_config_path, error)) {
                VP_INFO(vp_utils::string_format("[sample] reloaded config: %s", new_config_path.c_str()));
            } else {
                // invalid config never takes down the running pipeline.
                VP_WARN(vp_utils::string_format("[sample] reload failed: %s", error.c_str()));
            }
        } else if (command == "help") {
            std::cout << "commands:\n"
                      << "  update <node_id> <key> <value>\n"
                      << "  reload [config_path]\n"
                      << "  <empty line>  quit\n";
        } else {
            VP_WARN(vp_utils::string_format("[sample] unknown command: %s", command.c_str()));
        }
    }

    runner.stop();
    return 0;
}