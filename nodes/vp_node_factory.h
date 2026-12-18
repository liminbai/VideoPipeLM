#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "../third_party/nlohmann/json.hpp"
#include "vp_node.h"

namespace vp_nodes {

    // node factory, create vp_node instances from a type name and a params object
    // (usually parsed from a json pipeline configuration), used by pipeline
    // configuration runners such as vp_pipeline_runner.
    //
    // usage:
    //   1. register node types once, e.g. vp_register_builtin_node_types(vp_node_factory::instance())
    //      or register custom types with register_node_type(...).
    //   2. create nodes with create(node_name, type_name, params).
    //   3. optionally update runtime-tunable parameters with update_param(...),
    //      e.g. vp_rtsp_src_node's frame_interval_ms.
    class vp_node_factory {
    public:
        // create a node with the given node_name and params.
        using creator = std::function<std::shared_ptr<vp_node>(const std::string& node_name, const nlohmann::json& params)>;
        // update a runtime-tunable parameter of an already created node,
        // return true if the key is handled by this node type.
        using param_updater = std::function<bool(vp_node* node, const std::string& key, const nlohmann::json& value)>;

        static vp_node_factory& instance();

        // register a node type. an optional param_updater can be provided for
        // runtime parameter updates (see update_param).
        void register_node_type(const std::string& type_name, creator c, param_updater u = nullptr);
        // check whether a node type is registered.
        bool has_node_type(const std::string& type_name) const;
        // list all registered node type names, sorted alphabetically.
        std::vector<std::string> registered_node_types() const;

        // create a node. returns nullptr if type_name is not registered
        // or the creator throws.
        std::shared_ptr<vp_node> create(const std::string& node_name, const std::string& type_name, const nlohmann::json& params);

        // update a runtime parameter of an existing node, e.g. key="frame_interval_ms"
        // for type "rtsp_src". returns false if the node type or the key is not
        // supported for runtime update.
        bool update_param(vp_node* node, const std::string& type_name, const std::string& key, const nlohmann::json& value);

    private:
        vp_node_factory() = default;

        struct entry {
            creator create;
            param_updater update;
        };
        std::map<std::string, entry> entries_;
    };

    // register all built-in node types provided by this library, including:
    //   src : rtsp_src, file_src, image_src
    //   des : screen_des, rtmp_des, file_des, image_des
    //   mid : osd, split, yunet_face_detector, sface_feature_encoder, yolo_detector
    // register custom node types by calling register_node_type(...) directly.
    void vp_register_builtin_node_types(vp_node_factory& factory);
}