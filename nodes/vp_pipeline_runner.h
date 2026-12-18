#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../third_party/nlohmann/json.hpp"
#include "vp_node.h"

namespace vp_nodes {

    // pipeline runner, build and manage a pipeline described by a json configuration,
    // so that pipelines can be configured visually(or by hand) and take effect after start.
    //
    // configuration format:
    // {
    //   "name": "my_pipeline",                     // optional, for display only
    //   "nodes": [
    //     { "id": "src_0", "type": "rtsp_src",
    //       "params": { "channel_index": 0, "rtsp_url": "rtsp://...", "frame_interval_ms": 1000 } },
    //     { "id": "det_0", "type": "yunet_face_detector",
    //       "params": { "model_path": "./models/face.yml", "score_threshold": 0.7 } }
    //   ],
    //   "edges": [                                  // optional, data flows from 'from' to 'to'
    //     { "from": "src_0", "to": "det_0" }
    //   ]
    // }
    //
    // typical usage:
    //   vp_pipeline_runner runner;
    //   runner.load_config_from_file("./pipelines/demo.json");
    //   runner.start();                             // build + start in one call
    //   ...
    //   runner.update_node_param("src_0", "frame_interval_ms", 2000); // runtime tuning
    //   ...
    //   runner.stop();
    //
    // thread-safe: all public methods can be called from different threads.
    class vp_pipeline_runner {
    public:
        vp_pipeline_runner() = default;
        ~vp_pipeline_runner();

        // load configuration from a json file. parse and validate only,
        // pipeline is not built until build()/start() is called.
        // return false with a human-readable 'error' message on failure.
        bool load_config_from_file(const std::string& file_path, std::string& error);
        // load configuration from a json string, same as load_config_from_file.
        bool load_config_from_string(const std::string& json_str, std::string& error);

        // build nodes and wire them according to the loaded configuration.
        // any previously built pipeline is stopped and destroyed first.
        bool build(std::string& error);

        // build(if not built yet) and start all src nodes.
        bool start(std::string& error);

        // stop all src nodes and destroy the pipeline. safe to call multiple times.
        void stop();

        // stop + build + start, used for hot-reloading a modified configuration.
        bool reload(std::string& error);
        // reload the configuration from a json file and restart the pipeline.
        // the running pipeline is only stopped if the new file is valid, so a bad
        // config never takes down a working pipeline. returns false with 'error'.
        bool reload_from_file(const std::string& file_path, std::string& error);

        // update a runtime-tunable parameter of a node in the built pipeline,
        // e.g. update_node_param("src_0", "frame_interval_ms", 2000).
        // the update takes effect without restarting the pipeline.
        // return false with 'error' if the node, the type or the key does not
        // support runtime update.
        bool update_node_param(const std::string& node_id, const std::string& key, const nlohmann::json& value, std::string& error);

        // get a built node by its configuration id, nullptr if not built or not found.
        std::shared_ptr<vp_node> get_node(const std::string& node_id) const;
        // get all built nodes.
        std::vector<std::shared_ptr<vp_node>> get_nodes() const;
        // get the pipeline name from the loaded configuration, empty if none.
        std::string get_pipeline_name() const;
        // check whether the pipeline is built and not stopped.
        bool is_running() const;

    private:
        struct built_node {
            std::shared_ptr<vp_node> node;
            std::string type;
        };

        // validate the loaded configuration and build nodes + edges, caller holds the lock.
        bool do_build(std::string& error);
        // build(if needed) and start all src nodes, caller holds the lock.
        bool do_start(std::string& error);
        // stop src nodes and destroy built nodes, caller holds the lock.
        void do_stop();
        // pipeline name without locking, caller holds the lock.
        std::string name_unlocked() const;
        // validate a parsed config, caller holds the lock. no state is touched.
        bool validate_config(const nlohmann::json& config, std::string& error) const;

        mutable std::mutex mutex_;
        nlohmann::json config_;
        bool config_loaded_ = false;
        std::map<std::string, built_node> nodes_;
        std::vector<std::string> src_node_ids_;
        bool running_ = false;
    };
}