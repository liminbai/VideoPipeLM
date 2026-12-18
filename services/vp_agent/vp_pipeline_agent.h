#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "../../nodes/vp_pipeline_runner.h"
#include "../../third_party/nlohmann/json.hpp"

namespace vp_agent {

    // pipeline agent, manages multiple named vp_pipeline_runner instances and
    // exposes them as a service layer for an HTTP gateway(see main.cpp).
    // all public methods are thread-safe.
    class vp_pipeline_agent {
    public:
        static vp_pipeline_agent& instance();

        // list all pipelines: [{id, name, running, node_count}, ...]
        nlohmann::json list_pipelines();

        // create and start a pipeline with the given id and config.
        // returns false with 'error' if the id already exists or the config is invalid.
        bool create_pipeline(const std::string& id, const nlohmann::json& config, std::string& error);

        // get one pipeline: {id, name, running, config, nodes:[{id, type}, ...]}
        bool get_pipeline(const std::string& id, nlohmann::json& out, std::string& error);

        // replace the config of a running pipeline and restart it(hot reload).
        // on invalid config the old pipeline keeps running, returns false with 'error'.
        bool update_pipeline_config(const std::string& id, const nlohmann::json& config, std::string& error);

        // update a runtime-tunable parameter of a node, e.g. key="frame_interval_ms".
        bool update_node_param(const std::string& id, const std::string& node_id, const std::string& key, const nlohmann::json& value, std::string& error);

        // stop and remove a pipeline.
        bool delete_pipeline(const std::string& id, std::string& error);

        // registered node types of the factory, for frontend param forms.
        nlohmann::json node_types();

    private:
        vp_pipeline_agent() = default;

        struct entry {
            nlohmann::json config;
            std::shared_ptr<vp_nodes::vp_pipeline_runner> runner;
        };

        std::mutex mutex_;
        std::map<std::string, entry> pipelines_;
    };
}