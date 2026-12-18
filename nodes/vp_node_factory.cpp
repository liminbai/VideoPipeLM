#include <algorithm>
#include <mutex>
#include <stdexcept>
#include <vector>

#include "../utils/logger/vp_logger.h"
#include "vp_node_factory.h"
#include "vp_file_src_node.h"
#include "vp_image_src_node.h"
#include "vp_rtsp_src_node.h"
#include "vp_file_des_node.h"
#include "vp_image_des_node.h"
#include "vp_rtmp_des_node.h"
#include "vp_screen_des_node.h"
#include "osd/vp_osd_node.h"
#include "vp_split_node.h"
#include "infers/vp_sface_feature_encoder_node.h"
#include "infers/vp_yolo_detector_node.h"
#include "infers/vp_yunet_face_detector_node.h"
#include "infers/vp_trt_yolov8_detector.h"

namespace vp_nodes {

    vp_node_factory& vp_node_factory::instance() {
        static vp_node_factory factory;
        static std::once_flag flag;
        std::call_once(flag, [&]() {
            vp_register_builtin_node_types(factory);
        });
        return factory;
    }

    void vp_node_factory::register_node_type(const std::string& type_name, creator c, param_updater u) {
        if (entries_.find(type_name) != entries_.end()) {
            VP_WARN(vp_utils::string_format("[vp_node_factory] node type '%s' is re-registered, the new creator takes effect.", type_name.c_str()));
        }
        entries_[type_name] = {c, u};
    }

    bool vp_node_factory::has_node_type(const std::string& type_name) const {
        return entries_.find(type_name) != entries_.end();
    }

    std::vector<std::string> vp_node_factory::registered_node_types() const {
        std::vector<std::string> types;
        types.reserve(entries_.size());
        for (auto& pair : entries_) {
            types.push_back(pair.first);
        }
        std::sort(types.begin(), types.end());
        return types;
    }

    std::shared_ptr<vp_node> vp_node_factory::create(const std::string& node_name, const std::string& type_name, const nlohmann::json& params) {
        auto it = entries_.find(type_name);
        if (it == entries_.end()) {
            VP_WARN(vp_utils::string_format("[vp_node_factory] unknown node type '%s' for node '%s'.", type_name.c_str(), node_name.c_str()));
            return nullptr;
        }
        try {
            return it->second.create(node_name, params);
        } catch (const std::exception& e) {
            VP_WARN(vp_utils::string_format("[vp_node_factory] create node '%s' (type '%s') failed: %s", node_name.c_str(), type_name.c_str(), e.what()));
            return nullptr;
        }
    }

    bool vp_node_factory::update_param(vp_node* node, const std::string& type_name, const std::string& key, const nlohmann::json& value) {
        auto it = entries_.find(type_name);
        if (it == entries_.end() || it->second.update == nullptr || node == nullptr) {
            return false;
        }
        try {
            return it->second.update(node, key, value);
        } catch (const std::exception& e) {
            VP_WARN(vp_utils::string_format("[vp_node_factory] update param '%s' of node '%s' failed: %s", key.c_str(), node->node_name.c_str(), e.what()));
            return false;
        }
    }

    namespace {
        // get a param with default value, returns 'def' if the key is missing or null.
        template<typename T>
        T param(const nlohmann::json& params, const std::string& key, T def) {
            if (params.is_object() && params.contains(key) && !params[key].is_null()) {
                return params[key].get<T>();
            }
            return def;
        }

        // get a required string param, throws if missing.
        std::string required_param(const nlohmann::json& params, const std::string& key) {
            if (!params.is_object() || !params.contains(key) || params[key].is_null()) {
                throw std::runtime_error(vp_utils::string_format("required param '%s' is missing.", key.c_str()));
            }
            return params[key].get<std::string>();
        }

        // parse vp_size from {"width": w, "height": h}, returns {} if missing.
        vp_objects::vp_size param_size(const nlohmann::json& params, const std::string& key) {
            if (params.is_object() && params.contains(key) && params[key].is_object()) {
                return vp_objects::vp_size(param(params[key], "width", 0), param(params[key], "height", 0));
            }
            return vp_objects::vp_size();
        }

        // parse cv::Scalar from an array of 1~4 numbers.
        cv::Scalar param_scalar(const nlohmann::json& params, const std::string& key, cv::Scalar def) {
            if (params.is_object() && params.contains(key) && params[key].is_array()) {
                std::vector<double> values = params[key].get<std::vector<double>>();
                if (!values.empty()) {
                    while (values.size() < 4) {
                        values.push_back(values.back());
                    }
                    return cv::Scalar(values[0], values[1], values[2], values[3]);
                }
            }
            return def;
        }
    }

    void vp_register_builtin_node_types(vp_node_factory& factory) {
        /************************ src nodes ************************/
        factory.register_node_type("rtsp_src",
            [](const std::string& node_name, const nlohmann::json& params) -> std::shared_ptr<vp_node> {
                return std::make_shared<vp_rtsp_src_node>(
                    node_name,
                    param(params, "channel_index", 0),
                    required_param(params, "rtsp_url"),
                    param(params, "resize_ratio", 1.0f),
                    param(params, "gst_decoder_name", std::string("avdec_h264")),
                    param(params, "skip_interval", 0),
                    param(params, "frame_interval_ms", 0),
                    param(params, "reconnect_max", 3));
            },
            // runtime tunable: frame_interval_ms, e.g. 1000 by day and 2000 at night;
            // reconnect_max, the reconnect attempt limit before the channel stops.
            [](vp_node* node, const std::string& key, const nlohmann::json& value) -> bool {
                auto* rtsp_node = dynamic_cast<vp_rtsp_src_node*>(node);
                if (rtsp_node == nullptr) {
                    return false;
                }
                if (key == "frame_interval_ms") {
                    rtsp_node->set_frame_interval_ms(value.get<int>());
                    return true;
                }
                if (key == "reconnect_max") {
                    rtsp_node->set_reconnect_max(value.get<int>());
                    return true;
                }
                return false;
            });

        factory.register_node_type("file_src",
            [](const std::string& node_name, const nlohmann::json& params) -> std::shared_ptr<vp_node> {
                return std::make_shared<vp_file_src_node>(
                    node_name,
                    param(params, "channel_index", 0),
                    required_param(params, "file_path"),
                    param(params, "resize_ratio", 1.0f),
                    param(params, "cycle", true),
                    param(params, "gst_decoder_name", std::string("avdec_h264")),
                    param(params, "skip_interval", 0));
            });

        factory.register_node_type("image_src",
            [](const std::string& node_name, const nlohmann::json& params) -> std::shared_ptr<vp_node> {
                return std::make_shared<vp_image_src_node>(
                    node_name,
                    param(params, "channel_index", 0),
                    required_param(params, "port_or_location"),
                    param(params, "interval", 1),
                    param(params, "resize_ratio", 1.0f),
                    param(params, "cycle", true),
                    param(params, "gst_decoder_name", std::string("jpegdec")));
            });

        /************************ des nodes ************************/
        factory.register_node_type("screen_des",
            [](const std::string& node_name, const nlohmann::json& params) -> std::shared_ptr<vp_node> {
                return std::make_shared<vp_screen_des_node>(
                    node_name,
                    param(params, "channel_index", 0),
                    param(params, "osd", true),
                    param_size(params, "display_w_h"));
            });

        factory.register_node_type("rtmp_des",
            [](const std::string& node_name, const nlohmann::json& params) -> std::shared_ptr<vp_node> {
                return std::make_shared<vp_rtmp_des_node>(
                    node_name,
                    param(params, "channel_index", 0),
                    required_param(params, "rtmp_url"),
                    param_size(params, "resolution_w_h"),
                    param(params, "bitrate", 1024),
                    param(params, "osd", true),
                    param(params, "gst_encoder_name", std::string("x264enc")));
            });

        factory.register_node_type("file_des",
            [](const std::string& node_name, const nlohmann::json& params) -> std::shared_ptr<vp_node> {
                return std::make_shared<vp_file_des_node>(
                    node_name,
                    param(params, "channel_index", 0),
                    required_param(params, "save_dir"),
                    param(params, "name_prefix", std::string("")),
                    param(params, "max_duration_for_single_file", 2),
                    param_size(params, "resolution_w_h"),
                    param(params, "bitrate", 1024),
                    param(params, "osd", true),
                    param(params, "gst_encoder_name", std::string("x264enc")));
            });

        factory.register_node_type("image_des",
            [](const std::string& node_name, const nlohmann::json& params) -> std::shared_ptr<vp_node> {
                return std::make_shared<vp_image_des_node>(
                    node_name,
                    param(params, "channel_index", 0),
                    param(params, "location", std::string("./%d.jpg")),
                    param(params, "interval", 5),
                    param_size(params, "resolution_w_h"),
                    param(params, "osd", true),
                    param(params, "gst_encoder_name", std::string("jpegenc")));
            });

        /************************ mid nodes ************************/
        factory.register_node_type("osd",
            [](const std::string& node_name, const nlohmann::json& params) -> std::shared_ptr<vp_node> {
                return std::make_shared<vp_osd_node>(
                    node_name,
                    param(params, "font", std::string("")));
            });

        factory.register_node_type("split",
            [](const std::string& node_name, const nlohmann::json& params) -> std::shared_ptr<vp_node> {
                return std::make_shared<vp_split_node>(
                    node_name,
                    param(params, "split_with_channel_index", false),
                    param(params, "split_with_deep_copy", false));
            });

        factory.register_node_type("yunet_face_detector",
            [](const std::string& node_name, const nlohmann::json& params) -> std::shared_ptr<vp_node> {
                return std::make_shared<vp_yunet_face_detector_node>(
                    node_name,
                    required_param(params, "model_path"),
                    param(params, "score_threshold", 0.7f),
                    param(params, "nms_threshold", 0.5f),
                    param(params, "top_k", 50));
            });

        factory.register_node_type("sface_feature_encoder",
            [](const std::string& node_name, const nlohmann::json& params) -> std::shared_ptr<vp_node> {
                return std::make_shared<vp_sface_feature_encoder_node>(
                    node_name,
                    required_param(params, "model_path"));
            });

        factory.register_node_type("yolo_detector",
            [](const std::string& node_name, const nlohmann::json& params) -> std::shared_ptr<vp_node> {
                return std::make_shared<vp_yolo_detector_node>(
                    node_name,
                    required_param(params, "model_path"),
                    param(params, "model_config_path", std::string("")),
                    param(params, "labels_path", std::string("")),
                    param(params, "input_width", 416),
                    param(params, "input_height", 416),
                    param(params, "batch_size", 1),
                    param(params, "class_id_offset", 0),
                    param(params, "score_threshold", 0.5f),
                    param(params, "confidence_threshold", 0.5f),
                    param(params, "nms_threshold", 0.5f),
                    param(params, "scale", 1.0 / 255.0),
                    param_scalar(params, "mean", cv::Scalar(0)),
                    param_scalar(params, "std", cv::Scalar(1)),
                    param(params, "swap_rb", true));
            });

#ifdef VP_WITH_TRT
        // TensorRT-accelerated YOLOv8 detector (third_party/trt_yolov8, engine built from .wts).
        // Separate node type from the legacy "yolo_detector" (YOLOv5-family) pipeline.
        factory.register_node_type("trt_yolov8_detector",
            [](const std::string& node_name, const nlohmann::json& params) -> std::shared_ptr<vp_node> {
                return std::make_shared<vp_trt_yolov8_detector>(
                    node_name,
                    required_param(params, "model_path"),
                    param(params, "labels_path", std::string("")));
            });
#endif
    }
}