#pragma once

#include <atomic>
#include <string>

#include "vp_src_node.h"

namespace vp_nodes {
    // rtsp source node, receive video stream via rtsp protocal.
    // example:
    // rtsp://admin:admin12345@192.168.77.110:554/
    class vp_rtsp_src_node: public vp_src_node {
    private:
        /* data */
        // default(h264) pipeline template. note: must end with an appsink named
        // 'vpsink' in BGR format because the node reads frames with a direct
        // GStreamer appsink reader(not cv::VideoCapture). the template is rebuilt
        // at run time from the codec detected in the rtsp pre-check.
        std::string gst_template = "rtspsrc location=%s ! application/x-rtp,media=video ! rtph264depay ! h264parse ! %s ! videoconvert ! video/x-raw,format=BGR ! appsink name=vpsink max-buffers=1 drop=true";
        // time-based frame sampling interval(in milliseconds), 0 means disabled.
        // thread-safe, can be updated at runtime via set_frame_interval_ms(...).
        std::atomic<int> frame_interval_ms_{0};
        // max number of reopen(reconnect) attempts after a failed stream open.
        // once the number of consecutive open failures exceeds this limit, the
        // channel stops itself(no more GStreamer activity) instead of retrying
        // forever. thread-safe, can be updated at runtime via set_reconnect_max(...).
        std::atomic<int> reconnect_max_{3};
    protected:
        // re-implemetation
        virtual void handle_run() override;
    public:
        vp_rtsp_src_node(std::string node_name, 
                        int channel_index, 
                        std::string rtsp_url, 
                        float resize_ratio = 1.0,
                        std::string gst_decoder_name = "avdec_h264",
                        int skip_interval = 0,
                        int frame_interval_ms = 0,
                        int reconnect_max = 3);
        ~vp_rtsp_src_node();

        virtual std::string to_string() override;

        std::string rtsp_url;
        // set avdec_h264 as the default decoder, we can use hardware decoder instead.
        std::string gst_decoder_name = "avdec_h264";
        // 0 means no skip
        int skip_interval = 0;

        // update the time-based frame sampling interval(in milliseconds) at runtime.
        // a frame is emitted only when 'frame_interval_ms' has elapsed since the last emitted
        // frame of this channel, e.g. set 1000 by day and 2000 at night.
        // takes effect from the next frame. negative value is treated as 0.
        void set_frame_interval_ms(int frame_interval_ms);
        // get current time-based frame sampling interval(in milliseconds), 0 means disabled.
        int get_frame_interval_ms() const;

        // update the max reconnect attempts at runtime. when the number of
        // consecutive stream-open failures exceeds this limit, the channel stops
        // itself. takes effect from the next open failure. negative value is
        // treated as 0(no reconnect).
        void set_reconnect_max(int reconnect_max);
        // get current max reconnect attempts.
        int get_reconnect_max() const;
    };
}
