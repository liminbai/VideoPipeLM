#include <algorithm>
#include <fstream>
#include <sstream>

#include "../utils/logger/vp_logger.h"
#include "vp_node_factory.h"
#include "vp_pipeline_runner.h"
#include "vp_src_node.h"

namespace vp_nodes {

    vp_pipeline_runner::~vp_pipeline_runner() {
        do_stop();
    }

    bool vp_pipeline_runner::load_config_from_file(const std::string& file_path, std::string& error) {
        std::ifstream file(file_path);
        if (!file.is_open()) {
            error = vp_utils::string_format("open config file failed: %s", file_path.c_str());
            return false;
        }
        std::stringstream buffer;
        buffer << file.rdbuf();
        return load_config_from_string(buffer.str(), error);
    }

    bool vp_pipeline_runner::load_config_from_string(const std::string& json_str, std::string& error) {
        std::lock_guard<std::mutex> lock(mutex_);

        nlohmann::json config;
        try {
            config = nlohmann::json::parse(json_str);
        } catch (const std::exception& e) {
            error = vp_utils::string_format("parse json config failed: %s", e.what());
            return false;
        }
        if (!validate_config(config, error)) {
            return false;
        }

        // validation passed: replace the current config. a running pipeline is
        // stopped after the new config is accepted, so a bad config never tears
        // down a working pipeline.
        do_stop();
        config_ = config;
        config_loaded_ = true;
        return true;
    }

    bool vp_pipeline_runner::validate_config(const nlohmann::json& config, std::string& error) const {
        // validate basic structure: config must be an object with a 'nodes' array.
        if (!config.is_object()) {
            error = "invalid config: root must be a json object.";
            return false;
        }
        if (!config.contains("nodes") || !config["nodes"].is_array()) {
            error = "invalid config: 'nodes' must be an array.";
            return false;
        }

        // validate nodes: unique string 'id' and registered string 'type'.
        std::map<std::string, bool> id_exists;
        for (size_t i = 0; i < config["nodes"].size(); ++i) {
            const auto& node_cfg = config["nodes"][i];
            if (!node_cfg.is_object() || !node_cfg.contains("id") || !node_cfg["id"].is_string() ||
                !node_cfg.contains("type") || !node_cfg["type"].is_string()) {
                error = vp_utils::string_format("invalid config: nodes[%d] must have string 'id' and 'type'.", (int)i);
                return false;
            }
            std::string id = node_cfg["id"].get<std::string>();
            if (id.empty()) {
                error = vp_utils::string_format("invalid config: nodes[%d] has empty 'id'.", (int)i);
                return false;
            }
            if (id_exists.find(id) != id_exists.end()) {
                error = vp_utils::string_format("invalid config: duplicate node id '%s'.", id.c_str());
                return false;
            }
            id_exists[id] = true;
            if (!vp_node_factory::instance().has_node_type(node_cfg["type"].get<std::string>())) {
                error = vp_utils::string_format("invalid config: node '%s' has unregistered type '%s'.", id.c_str(), node_cfg["type"].get<std::string>().c_str());
                return false;
            }
        }

        // validate edges: 'from'/'to' must reference existing node ids, no self-loop.
        if (config.contains("edges") && !config["edges"].is_null()) {
            if (!config["edges"].is_array()) {
                error = "invalid config: 'edges' must be an array.";
                return false;
            }
            for (size_t i = 0; i < config["edges"].size(); ++i) {
                const auto& edge_cfg = config["edges"][i];
                if (!edge_cfg.is_object() || !edge_cfg.contains("from") || !edge_cfg["from"].is_string() ||
                    !edge_cfg.contains("to") || !edge_cfg["to"].is_string()) {
                    error = vp_utils::string_format("invalid config: edges[%d] must have string 'from' and 'to'.", (int)i);
                    return false;
                }
                std::string from = edge_cfg["from"].get<std::string>();
                std::string to = edge_cfg["to"].get<std::string>();
                if (id_exists.find(from) == id_exists.end()) {
                    error = vp_utils::string_format("invalid config: edges[%d] references unknown node '%s'.", (int)i, from.c_str());
                    return false;
                }
                if (id_exists.find(to) == id_exists.end()) {
                    error = vp_utils::string_format("invalid config: edges[%d] references unknown node '%s'.", (int)i, to.c_str());
                    return false;
                }
                if (from == to) {
                    error = vp_utils::string_format("invalid config: edges[%d] is a self-loop on node '%s'.", (int)i, from.c_str());
                    return false;
                }
            }
        }

        // detect cycles with Kahn's algorithm, so invalid configs fail fast.
        {
            std::map<std::string, std::vector<std::string>> next_nodes_of;
            std::map<std::string, int> in_degree;
            for (const auto& node_cfg : config["nodes"]) {
                std::string id = node_cfg["id"].get<std::string>();
                next_nodes_of[id] = {};
                in_degree[id] = 0;
            }
            if (config.contains("edges") && config["edges"].is_array()) {
                for (const auto& edge_cfg : config["edges"]) {
                    std::string from = edge_cfg["from"].get<std::string>();
                    std::string to = edge_cfg["to"].get<std::string>();
                    next_nodes_of[from].push_back(to);
                    in_degree[to]++;
                }
            }
            std::vector<std::string> queue;
            for (auto& pair : in_degree) {
                if (pair.second == 0) {
                    queue.push_back(pair.first);
                }
            }
            size_t visited = 0;
            for (size_t i = 0; i < queue.size(); ++i) {
                visited++;
                for (auto& next_id : next_nodes_of[queue[i]]) {
                    if (--in_degree[next_id] == 0) {
                        queue.push_back(next_id);
                    }
                }
            }
            if (visited != in_degree.size()) {
                error = "invalid config: cycle detected in 'edges'.";
                return false;
            }
        }
        return true;
    }

    bool vp_pipeline_runner::build(std::string& error) {
        std::lock_guard<std::mutex> lock(mutex_);
        return do_build(error);
    }

    bool vp_pipeline_runner::do_build(std::string& error) {
        if (!config_loaded_) {
            error = "no config loaded.";
            return false;
        }
        // a previously built pipeline must be stopped first.
        do_stop();

        // detect cycles with Kahn's algorithm before creating any node,
        // so a cyclic config fails fast without leaving partial state.
        std::map<std::string, std::vector<std::string>> pre_nodes_of; // node id -> pre node ids
        std::map<std::string, std::vector<std::string>> next_nodes_of; // node id -> next node ids
        std::map<std::string, int> in_degree;
        for (const auto& node_cfg : config_["nodes"]) {
            std::string id = node_cfg["id"].get<std::string>();
            pre_nodes_of[id] = {};
            next_nodes_of[id] = {};
            in_degree[id] = 0;
        }
        if (config_.contains("edges") && config_["edges"].is_array()) {
            for (const auto& edge_cfg : config_["edges"]) {
                std::string from = edge_cfg["from"].get<std::string>();
                std::string to = edge_cfg["to"].get<std::string>();
                pre_nodes_of[to].push_back(from);
                next_nodes_of[from].push_back(to);
                in_degree[to]++;
            }
        }
        {
            std::vector<std::string> queue;
            for (auto& pair : in_degree) {
                if (pair.second == 0) {
                    queue.push_back(pair.first);
                }
            }
            size_t visited = 0;
            for (size_t i = 0; i < queue.size(); ++i) {
                visited++;
                for (auto& next_id : next_nodes_of[queue[i]]) {
                    if (--in_degree[next_id] == 0) {
                        queue.push_back(next_id);
                    }
                }
            }
            if (visited != in_degree.size()) {
                error = "invalid config: cycle detected in 'edges'.";
                return false;
            }
        }

        // create all nodes via the factory.
        for (const auto& node_cfg : config_["nodes"]) {
            std::string id = node_cfg["id"].get<std::string>();
            std::string type = node_cfg["type"].get<std::string>();
            nlohmann::json params = node_cfg.contains("params") ? node_cfg["params"] : nlohmann::json::object();
            auto node = vp_node_factory::instance().create(id, type, params);
            if (node == nullptr) {
                // rollback: destroy created nodes to keep state clean.
                nodes_.clear();
                src_node_ids_.clear();
                error = vp_utils::string_format("create node '%s' (type '%s') failed, check its 'params'.", id.c_str(), type.c_str());
                return false;
            }
            nodes_[id] = {node, type};
        }

        // wire edges: attach each node to its previous nodes.
        // validate the node-kind constraints first, because vp_node::attach_to() throws
        // on invalid topologies (src node with previous nodes, des node with next nodes).
        if (config_.contains("edges") && config_["edges"].is_array()) {
            for (const auto& edge_cfg : config_["edges"]) {
                std::string from = edge_cfg["from"].get<std::string>();
                std::string to = edge_cfg["to"].get<std::string>();
                if (nodes_[to].node->node_type() == vp_node_type::SRC) {
                    error = vp_utils::string_format("invalid config: src node '%s' must not have previous nodes(edge '%s' -> '%s').", to.c_str(), from.c_str(), to.c_str());
                    nodes_.clear();
                    return false;
                }
                if (nodes_[from].node->node_type() == vp_node_type::DES) {
                    error = vp_utils::string_format("invalid config: des node '%s' must not have next nodes(edge '%s' -> '%s').", from.c_str(), from.c_str(), to.c_str());
                    nodes_.clear();
                    return false;
                }
            }
            for (const auto& edge_cfg : config_["edges"]) {
                std::string from = edge_cfg["from"].get<std::string>();
                std::string to = edge_cfg["to"].get<std::string>();
                try {
                    nodes_[to].node->attach_to({nodes_[from].node});
                } catch (const std::exception& e) {
                    error = vp_utils::string_format("invalid config: attach '%s' to '%s' failed: %s", to.c_str(), from.c_str(), e.what());
                    nodes_.clear();
                    return false;
                }
            }
        }

        // collect src nodes for start/stop. only nodes that really are vp_src_node
        // can start a pipeline; a config with none is invalid.
        src_node_ids_.clear();
        for (auto& pair : nodes_) {
            if (pair.second.node->node_type() == vp_node_type::SRC) {
                src_node_ids_.push_back(pair.first);
            }
        }
        if (src_node_ids_.empty()) {
            error = "invalid config: pipeline has no src node.";
            nodes_.clear();
            return false;
        }

        running_ = true;
        VP_INFO(vp_utils::string_format("[vp_pipeline_runner] pipeline '%s' built with %d nodes, %d src nodes.",
                                        name_unlocked().c_str(), (int)nodes_.size(), (int)src_node_ids_.size()));
        return true;
    }

    bool vp_pipeline_runner::start(std::string& error) {
        std::lock_guard<std::mutex> lock(mutex_);
        return do_start(error);
    }

    bool vp_pipeline_runner::do_start(std::string& error) {
        if (!running_) {
            if (!do_build(error)) {
                return false;
            }
        }
        for (auto& src_id : src_node_ids_) {
            auto src_node = std::dynamic_pointer_cast<vp_src_node>(nodes_[src_id].node);
            if (src_node != nullptr) {
                src_node->start();
            }
        }
        VP_INFO(vp_utils::string_format("[vp_pipeline_runner] pipeline '%s' started.", name_unlocked().c_str()));
        return true;
    }

    void vp_pipeline_runner::stop() {
        std::lock_guard<std::mutex> lock(mutex_);
        do_stop();
    }

    void vp_pipeline_runner::do_stop() {
        if (!running_) {
            return;
        }
        // stop src nodes first, then detach the whole graph recursively.
        for (auto& src_id : src_node_ids_) {
            auto it = nodes_.find(src_id);
            if (it == nodes_.end()) {
                continue;
            }
            auto src_node = std::dynamic_pointer_cast<vp_src_node>(it->second.node);
            if (src_node != nullptr) {
                src_node->stop();
            }
        }
        for (auto& src_id : src_node_ids_) {
            auto it = nodes_.find(src_id);
            if (it != nodes_.end()) {
                it->second.node->detach_recursively();
            }
        }
        nodes_.clear();
        src_node_ids_.clear();
        running_ = false;
        VP_INFO("[vp_pipeline_runner] pipeline stopped.");
    }

    bool vp_pipeline_runner::reload(std::string& error) {
        std::lock_guard<std::mutex> lock(mutex_);
        do_stop();
        return do_start(error);
    }

    bool vp_pipeline_runner::reload_from_file(const std::string& file_path, std::string& error) {
        std::lock_guard<std::mutex> lock(mutex_);
        std::ifstream file(file_path);
        if (!file.is_open()) {
            error = vp_utils::string_format("open config file failed: %s", file_path.c_str());
            return false;
        }
        std::stringstream buffer;
        buffer << file.rdbuf();

        nlohmann::json config;
        try {
            config = nlohmann::json::parse(buffer.str());
        } catch (const std::exception& e) {
            error = vp_utils::string_format("parse json config failed: %s", e.what());
            return false;
        }
        if (!validate_config(config, error)) {
            return false;
        }

        // the new config is valid: stop the old pipeline and start the new one.
        do_stop();
        config_ = config;
        config_loaded_ = true;
        return do_start(error);
    }

    bool vp_pipeline_runner::update_node_param(const std::string& node_id, const std::string& key, const nlohmann::json& value, std::string& error) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) {
            error = "pipeline is not running.";
            return false;
        }
        auto it = nodes_.find(node_id);
        if (it == nodes_.end()) {
            error = vp_utils::string_format("node '%s' not found in the pipeline.", node_id.c_str());
            return false;
        }
        if (!vp_node_factory::instance().update_param(it->second.node.get(), it->second.type, key, value)) {
            error = vp_utils::string_format("param '%s' of node '%s' (type '%s') does not support runtime update.", key.c_str(), node_id.c_str(), it->second.type.c_str());
            return false;
        }
        VP_INFO(vp_utils::string_format("[vp_pipeline_runner] updated param '%s' of node '%s'.", key.c_str(), node_id.c_str()));
        return true;
    }

    std::shared_ptr<vp_node> vp_pipeline_runner::get_node(const std::string& node_id) const {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = nodes_.find(node_id);
        return it == nodes_.end() ? nullptr : it->second.node;
    }

    std::vector<std::shared_ptr<vp_node>> vp_pipeline_runner::get_nodes() const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<std::shared_ptr<vp_node>> result;
        result.reserve(nodes_.size());
        for (auto& pair : nodes_) {
            result.push_back(pair.second.node);
        }
        return result;
    }

    std::string vp_pipeline_runner::get_pipeline_name() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return name_unlocked();
    }

    std::string vp_pipeline_runner::name_unlocked() const {
        if (config_loaded_ && config_.contains("name") && config_["name"].is_string()) {
            return config_["name"].get<std::string>();
        }
        return "";
    }

    bool vp_pipeline_runner::is_running() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return running_;
    }
}