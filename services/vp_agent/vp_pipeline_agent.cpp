#include "../../nodes/vp_node_factory.h"
#include "../../utils/logger/vp_logger.h"
#include "vp_pipeline_agent.h"

namespace vp_agent {

    vp_pipeline_agent& vp_pipeline_agent::instance() {
        static vp_pipeline_agent agent;
        return agent;
    }

    nlohmann::json vp_pipeline_agent::list_pipelines() {
        std::lock_guard<std::mutex> lock(mutex_);
        nlohmann::json result = nlohmann::json::array();
        for (auto& pair : pipelines_) {
            nlohmann::json item;
            item["id"] = pair.first;
            item["name"] = pair.second.runner->get_pipeline_name();
            item["running"] = pair.second.runner->is_running();
            item["node_count"] = pair.second.config.contains("nodes") ? (int)pair.second.config["nodes"].size() : 0;
            result.push_back(item);
        }
        return result;
    }

    bool vp_pipeline_agent::create_pipeline(const std::string& id, const nlohmann::json& config, std::string& error) {
        if (id.empty()) {
            error = "pipeline id must not be empty.";
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (pipelines_.find(id) != pipelines_.end()) {
            error = vp_utils::string_format("pipeline '%s' already exists.", id.c_str());
            return false;
        }

        auto runner = std::make_shared<vp_nodes::vp_pipeline_runner>();
        if (!runner->load_config_from_string(config.dump(), error)) {
            return false;
        }
        if (!runner->start(error)) {
            return false;
        }

        pipelines_[id] = {config, runner};
        VP_INFO(vp_utils::string_format("[vp_pipeline_agent] pipeline '%s' created and started.", id.c_str()));
        return true;
    }

    bool vp_pipeline_agent::get_pipeline(const std::string& id, nlohmann::json& out, std::string& error) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = pipelines_.find(id);
        if (it == pipelines_.end()) {
            error = vp_utils::string_format("pipeline '%s' not found.", id.c_str());
            return false;
        }
        out["id"] = id;
        out["name"] = it->second.runner->get_pipeline_name();
        out["running"] = it->second.runner->is_running();
        out["config"] = it->second.config;
        out["nodes"] = nlohmann::json::array();
        if (it->second.config.contains("nodes") && it->second.config["nodes"].is_array()) {
            for (const auto& node_cfg : it->second.config["nodes"]) {
                nlohmann::json node_item;
                node_item["id"] = node_cfg.value("id", "");
                node_item["type"] = node_cfg.value("type", "");
                out["nodes"].push_back(node_item);
            }
        }
        return true;
    }

    bool vp_pipeline_agent::update_pipeline_config(const std::string& id, const nlohmann::json& config, std::string& error) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = pipelines_.find(id);
        if (it == pipelines_.end()) {
            error = vp_utils::string_format("pipeline '%s' not found.", id.c_str());
            return false;
        }
        // load_config_from_string validates first and only stops the old pipeline
        // when the new config is valid, so an invalid update never takes the
        // running pipeline down.
        if (!it->second.runner->load_config_from_string(config.dump(), error)) {
            return false;
        }
        if (!it->second.runner->start(error)) {
            return false;
        }
        it->second.config = config;
        VP_INFO(vp_utils::string_format("[vp_pipeline_agent] pipeline '%s' config updated and restarted.", id.c_str()));
        return true;
    }

    bool vp_pipeline_agent::update_node_param(const std::string& id, const std::string& node_id, const std::string& key, const nlohmann::json& value, std::string& error) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = pipelines_.find(id);
        if (it == pipelines_.end()) {
            error = vp_utils::string_format("pipeline '%s' not found.", id.c_str());
            return false;
        }
        if (!it->second.runner->update_node_param(node_id, key, value, error)) {
            return false;
        }
        return true;
    }

    bool vp_pipeline_agent::delete_pipeline(const std::string& id, std::string& error) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = pipelines_.find(id);
        if (it == pipelines_.end()) {
            error = vp_utils::string_format("pipeline '%s' not found.", id.c_str());
            return false;
        }
        it->second.runner->stop();
        pipelines_.erase(it);
        VP_INFO(vp_utils::string_format("[vp_pipeline_agent] pipeline '%s' deleted.", id.c_str()));
        return true;
    }

    nlohmann::json vp_pipeline_agent::node_types() {
        auto types = vp_nodes::vp_node_factory::instance().registered_node_types();
        return nlohmann::json(types);
    }
}