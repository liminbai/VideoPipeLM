

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <openssl/evp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <gst/app/gstappsink.h>
#include <gst/gst.h>

#include <opencv2/core/core.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/videoio.hpp>

#include "vp_rtsp_src_node.h"
#include "../utils/vp_utils.h"

namespace {

    // ---- minimal RTSP auth probe(plain sockets, no GStreamer) ----
    // before building any GStreamer pipeline, verify that the camera accepts the
    // credentials embedded in the rtsp url. a definitive rejection(401 after a
    // proper Basic/Digest attempt) never fixes itself by retrying, and repeated
    // failed rtspsrc opens against a rejecting camera carry a small probability of
    // crashing inside GStreamer teardown. connection-level problems are reported
    // as inconclusive so the normal bounded reopen loop takes over.

    enum class rtsp_probe_result { ok, rejected, inconclusive };

    std::string probe_md5_hex(const std::string& input) {
        unsigned char digest[EVP_MAX_MD_SIZE];
        unsigned int len = 0;
        if (EVP_Digest(input.data(), input.size(), digest, &len, EVP_md5(), nullptr) != 1) {
            return "";
        }
        static const char* hex = "0123456789abcdef";
        std::string out;
        out.reserve(len * 2);
        for (unsigned int i = 0; i < len; i++) {
            out.push_back(hex[digest[i] >> 4]);
            out.push_back(hex[digest[i] & 0x0F]);
        }
        return out;
    }

    std::string probe_base64_encode(const std::string& in) {
        static const char* tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        int val = 0, valb = -6;
        for (unsigned char c : in) {
            val = (val << 8) + c;
            valb += 8;
            while (valb >= 0) {
                out.push_back(tbl[(val >> valb) & 0x3F]);
                valb -= 6;
            }
        }
        if (valb > -6) out.push_back(tbl[((val << 8) >> (valb + 8)) & 0x3F]);
        while (out.size() % 4) out.push_back('=');
        return out;
    }

    struct rtsp_endpoint {
        std::string user;
        std::string pass;
        std::string host;
        int port = 554;
        std::string request_uri;      // url without userinfo, used in the request line
        bool has_credentials = false;
    };

    // parse rtsp://[user[:pass]@]host[:port]/path[?query]
    bool probe_parse_rtsp_url(const std::string& url, rtsp_endpoint& ep) {
        const std::string scheme = "rtsp://";
        if (url.rfind(scheme, 0) != 0) return false;
        std::string rest = url.substr(scheme.size());
        size_t path_start = rest.find('/');
        std::string authority = (path_start == std::string::npos) ? rest : rest.substr(0, path_start);
        std::string path_query = (path_start == std::string::npos) ? "" : rest.substr(path_start);
        std::string hostport = authority;
        size_t at = authority.rfind('@');
        if (at != std::string::npos) {
            std::string userinfo = authority.substr(0, at);
            hostport = authority.substr(at + 1);
            size_t colon = userinfo.find(':');
            if (colon != std::string::npos) {
                ep.user = userinfo.substr(0, colon);
                ep.pass = userinfo.substr(colon + 1);
            } else {
                ep.user = userinfo;
            }
            ep.has_credentials = !ep.user.empty();
        }
        if (!hostport.empty() && hostport[0] == '[') {
            size_t bracket = hostport.find(']');
            if (bracket == std::string::npos) return false;
            ep.host = hostport.substr(1, bracket - 1);
            if (bracket + 1 < hostport.size() && hostport[bracket + 1] == ':') {
                ep.port = std::atoi(hostport.c_str() + bracket + 2);
            }
        } else {
            size_t colon = hostport.rfind(':');
            if (colon != std::string::npos) {
                ep.host = hostport.substr(0, colon);
                ep.port = std::atoi(hostport.c_str() + colon + 1);
            } else {
                ep.host = hostport;
            }
        }
        if (ep.host.empty() || ep.port <= 0 || ep.port > 65535) return false;
        // standard RTSP clients send the url without userinfo and authenticate
        // via the Authorization header, so do the same here.
        ep.request_uri = scheme + hostport + path_query;
        return true;
    }

    // blocking-with-timeout TCP connect. returns fd or -1.
    int probe_connect(const rtsp_endpoint& ep, int timeout_sec) {
        struct addrinfo hints;
        std::memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        struct addrinfo* res = nullptr;
        std::string port_str = std::to_string(ep.port);
        if (getaddrinfo(ep.host.c_str(), port_str.c_str(), &hints, &res) != 0 || res == nullptr) {
            return -1;
        }
        int fd = -1;
        for (struct addrinfo* p = res; p != nullptr; p = p->ai_next) {
            fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
            if (fd < 0) continue;
            int flags = fcntl(fd, F_GETFL, 0);
            fcntl(fd, F_SETFL, flags | O_NONBLOCK);
            int rv = connect(fd, p->ai_addr, p->ai_addrlen);
            if (rv < 0 && (errno == EINPROGRESS || errno == EINTR)) {
                struct pollfd pfd;
                pfd.fd = fd;
                pfd.events = POLLOUT;
                pfd.revents = 0;
                rv = poll(&pfd, 1, timeout_sec * 1000);
                if (rv > 0) {
                    int so_error = 0;
                    socklen_t len = sizeof(so_error);
                    getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &len);
                    rv = (so_error == 0) ? 0 : -1;
                } else {
                    rv = -1;
                }
            }
            fcntl(fd, F_SETFL, flags);
            if (rv == 0) break;
            close(fd);
            fd = -1;
        }
        freeaddrinfo(res);
        if (fd >= 0) {
            struct timeval tv;
            tv.tv_sec = timeout_sec;
            tv.tv_usec = 0;
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        }
        return fd;
    }

    bool probe_send_all(int fd, const std::string& data) {
        size_t sent = 0;
        while (sent < data.size()) {
            ssize_t n = send(fd, data.data() + sent, data.size() - sent, 0);
            if (n <= 0) return false;
            sent += static_cast<size_t>(n);
        }
        return true;
    }

    std::string probe_find_header(const std::string& resp, const std::string& name);

    // read the response headers and, when Content-Length is present, the body
    // (a DESCRIBE reply carries the SDP in the body, needed for codec detection).
    std::string probe_recv_response(int fd) {
        std::string buf;
        char tmp[4096];
        while (buf.find("\r\n\r\n") == std::string::npos && buf.size() <= 65536) {
            ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
            if (n <= 0) break;
            buf.append(tmp, static_cast<size_t>(n));
        }
        size_t hdr_end = buf.find("\r\n\r\n");
        if (hdr_end == std::string::npos) return buf;
        std::string cl = probe_find_header(buf, "Content-Length");
        if (!cl.empty()) {
            const long body_len = std::atol(cl.c_str());
            const size_t body_start = hdr_end + 4;
            while (body_len > 0 && buf.size() < body_start + static_cast<size_t>(body_len) && buf.size() <= 65536) {
                ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
                if (n <= 0) break;
                buf.append(tmp, static_cast<size_t>(n));
            }
        }
        return buf;
    }

    int probe_parse_status(const std::string& resp) {
        // expect "RTSP/1.0 <code> <reason>"
        size_t sp1 = resp.find(' ');
        if (sp1 == std::string::npos) return 0;
        size_t sp2 = resp.find(' ', sp1 + 1);
        std::string code_str = resp.substr(sp1 + 1, (sp2 == std::string::npos) ? std::string::npos : sp2 - sp1 - 1);
        return std::atoi(code_str.c_str());
    }

    std::string probe_find_header(const std::string& resp, const std::string& name) {
        size_t hdr_end = resp.find("\r\n\r\n");
        std::string header_block = (hdr_end == std::string::npos) ? resp : resp.substr(0, hdr_end);
        std::string lname = name;
        std::transform(lname.begin(), lname.end(), lname.begin(), ::tolower);
        size_t line_start = 0;
        while (line_start < header_block.size()) {
            size_t line_end = header_block.find("\r\n", line_start);
            if (line_end == std::string::npos) line_end = header_block.size();
            std::string line = header_block.substr(line_start, line_end - line_start);
            size_t colon = line.find(':');
            if (colon != std::string::npos) {
                std::string key = line.substr(0, colon);
                std::transform(key.begin(), key.end(), key.begin(), ::tolower);
                if (key == lname) {
                    std::string val = line.substr(colon + 1);
                    size_t s = val.find_first_not_of(" \t");
                    return (s == std::string::npos) ? "" : val.substr(s);
                }
            }
            line_start = line_end + 2;
        }
        return "";
    }

    // extract the video codec name from the SDP body of a DESCRIBE reply,
    // e.g. "a=rtpmap:98 H265/90000" -> "H265". empty if not found.
    std::string probe_parse_video_codec(const std::string& resp) {
        size_t hdr_end = resp.find("\r\n\r\n");
        if (hdr_end == std::string::npos) return "";
        std::string body = resp.substr(hdr_end + 4);
        size_t m_pos = body.find("m=video");
        if (m_pos == std::string::npos) return "";
        size_t m_end = body.find("\nm=", m_pos + 1);
        std::string section = (m_end == std::string::npos) ? body.substr(m_pos) : body.substr(m_pos, m_end - m_pos);
        size_t rtp_pos = section.find("a=rtpmap:");
        if (rtp_pos == std::string::npos) return "";
        size_t name_start = rtp_pos + 9; // after "a=rtpmap:"
        size_t sp = section.find(' ', name_start);
        if (sp == std::string::npos) return "";
        size_t name_begin = sp + 1;
        while (name_begin < section.size() && (section[name_begin] == ' ' || section[name_begin] == '\t')) name_begin++;
        size_t name_end = section.find('/', name_begin);
        if (name_end == std::string::npos) name_end = section.find('\r', name_begin);
        if (name_end == std::string::npos || name_end <= name_begin) return "";
        std::string codec = section.substr(name_begin, name_end - name_begin);
        std::transform(codec.begin(), codec.end(), codec.begin(), ::toupper);
        return codec;
    }

    // extract key="value" or key=value from an auth challenge.
    std::string probe_extract_param(const std::string& input, const std::string& key) {
        size_t pos = 0;
        while ((pos = input.find(key, pos)) != std::string::npos) {
            size_t after = pos + key.size();
            // the key must not be a suffix of a longer token(e.g. 'nonce' in 'xnonce')
            if (after == input.size() || input[after] == '=' || input[after] == ' ' || input[after] == ',' || input[after] == '"') {
                break;
            }
            pos = after;
        }
        if (pos == std::string::npos) return "";
        size_t p = pos + key.size();
        while (p < input.size() && (input[p] == ' ' || input[p] == '=')) p++;
        if (p >= input.size()) return "";
        if (input[p] == '"') {
            size_t end = input.find('"', p + 1);
            return (end == std::string::npos) ? "" : input.substr(p + 1, end - p - 1);
        }
        size_t end = input.find_first_of(",;", p);
        return input.substr(p, end - p);
    }

    std::string probe_lower(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(), ::tolower);
        return s;
    }

    // build the Authorization header for a Digest/Basic challenge.
    // returns empty string when the scheme is unsupported or the challenge is malformed.
    std::string probe_build_authorization(const rtsp_endpoint& ep, const std::string& challenge, const std::string& uri) {
        std::string scheme = challenge;
        size_t sp = challenge.find_first_of(" \t");
        if (sp != std::string::npos) scheme = challenge.substr(0, sp);
        scheme = probe_lower(scheme);
        if (scheme == "basic") {
            return "Authorization: Basic " + probe_base64_encode(ep.user + ":" + ep.pass);
        }
        if (scheme == "digest") {
            std::string realm = probe_extract_param(challenge, "realm");
            std::string nonce = probe_extract_param(challenge, "nonce");
            std::string qop = probe_extract_param(challenge, "qop");
            if (realm.empty() || nonce.empty()) return "";
            std::string ha1 = probe_md5_hex(ep.user + ":" + realm + ":" + ep.pass);
            std::string ha2 = probe_md5_hex("DESCRIBE:" + uri);
            std::string response, extra;
            if (qop.find("auth") != std::string::npos) {
                std::string cnonce = probe_md5_hex(ep.host + ":" + std::to_string(::time(nullptr)));
                response = probe_md5_hex(ha1 + ":" + nonce + ":00000001:" + cnonce + ":auth:" + ha2);
                extra = ", qop=auth, nc=00000001, cnonce=\"" + cnonce + "\"";
            } else {
                response = probe_md5_hex(ha1 + ":" + nonce + ":" + ha2);
            }
            return "Authorization: Digest username=\"" + ep.user + "\", realm=\"" + realm +
                   "\", nonce=\"" + nonce + "\", uri=\"" + uri + "\", response=\"" + response + "\"" + extra;
        }
        return "";
    }

    rtsp_probe_result probe_rtsp_auth(const std::string& url, std::string& detail, std::string& codec_out) {
        codec_out.clear();
        rtsp_endpoint ep;
        if (!probe_parse_rtsp_url(url, ep)) {
            detail = "cannot parse rtsp url";
            return rtsp_probe_result::inconclusive;
        }
        int fd = probe_connect(ep, 3);
        if (fd < 0) {
            detail = "connect to " + ep.host + ":" + std::to_string(ep.port) + " failed(unreachable or timeout)";
            return rtsp_probe_result::inconclusive;
        }
        auto do_describe = [&](const std::string& auth_header) -> std::string {
            std::string req = "DESCRIBE " + ep.request_uri + " RTSP/1.0\r\n"
                              "CSeq: 1\r\n"
                              "User-Agent: VideoPipe/1.0\r\n";
            if (!auth_header.empty()) req += auth_header + "\r\n";
            req += "\r\n";
            if (!probe_send_all(fd, req)) return "";
            return probe_recv_response(fd);
        };

        rtsp_probe_result result = rtsp_probe_result::inconclusive;
        std::string resp = do_describe("");
        int status = probe_parse_status(resp);
        if (status >= 200 && status < 300) {
            result = rtsp_probe_result::ok;
            detail = "connection accepted(status " + std::to_string(status) + ")";
            codec_out = probe_parse_video_codec(resp);
        } else if (status == 401) {
            if (!ep.has_credentials) {
                result = rtsp_probe_result::rejected;
                detail = "camera requires authentication but rtsp_url contains no credentials";
            } else {
                std::string challenge = probe_find_header(resp, "WWW-Authenticate");
                std::string auth = probe_build_authorization(ep, challenge, ep.request_uri);
                if (auth.empty()) {
                    detail = "unsupported auth scheme or malformed challenge, falling back to reopen loop";
                } else {
                    std::string resp2 = do_describe(auth);
                    int status2 = probe_parse_status(resp2);
                    if (status2 >= 200 && status2 < 300) {
                        result = rtsp_probe_result::ok;
                        detail = "authentication accepted(status " + std::to_string(status2) + ")";
                        codec_out = probe_parse_video_codec(resp2);
                    } else if (status2 == 401) {
                        result = rtsp_probe_result::rejected;
                        detail = "authentication rejected(401 after Basic/Digest attempt): check the username/password in rtsp_url,"
                                 " or the camera may be blocking this host after repeated failed attempts";
                    } else if (status2 >= 500) {
                        detail = "server error(status " + std::to_string(status2) + "), falling back to reopen loop";
                    } else {
                        result = rtsp_probe_result::rejected;
                        detail = "server rejected the authenticated request(status " + std::to_string(status2) + "): check rtsp_url path/credentials";
                    }
                }
            }
        } else if (status == 0) {
            detail = "no valid rtsp response(from camera or timeout)";
        } else if (status >= 500) {
            detail = "server error(status " + std::to_string(status) + "), falling back to reopen loop";
        } else {
            result = rtsp_probe_result::rejected;
            detail = "server returned status " + std::to_string(status) + ": check rtsp_url";
        }
        close(fd);
        return result;
    }

    // build the GStreamer pipeline string for the detected video codec.
    // the depayloader/deparser MUST match the stream codec(rtph264depay cannot
    // link to H.265 rtp caps), the decoder stays overridable via gst_decoder_name.
    // unknown codecs fall back to decodebin, which auto-selects the full chain.
    // returns empty when the codec is unknown(keep the configured default template).
    std::string probe_build_gst_template(const std::string& codec, const std::string& rtsp_url, const std::string& gst_decoder_name) {
        const std::string sink_tail = " ! videoconvert ! video/x-raw,format=BGR ! appsink name=vpsink max-buffers=1 drop=true";
        std::string c = codec;
        std::transform(c.begin(), c.end(), c.begin(), ::toupper);
        const bool default_decoder = gst_decoder_name.empty() || gst_decoder_name == "avdec_h264";
        if (c == "H264") {
            std::string decoder = gst_decoder_name.empty() ? std::string("avdec_h264") : gst_decoder_name;
            return "rtspsrc location=" + rtsp_url + " ! application/x-rtp,media=video ! rtph264depay ! h264parse ! " +
                   decoder + sink_tail;
        }
        if (c == "H265" || c == "HEVC") {
            std::string decoder = default_decoder ? std::string("avdec_h265") : gst_decoder_name;
            return "rtspsrc location=" + rtsp_url + " ! application/x-rtp,media=video ! rtph265depay ! h265parse ! " +
                   decoder + sink_tail;
        }
        if (c == "MPEG4" || c == "MP4V-ES" || c == "MP4V") {
            std::string decoder = default_decoder ? std::string("avdec_mpeg4") : gst_decoder_name;
            return "rtspsrc location=" + rtsp_url + " ! application/x-rtp,media=video ! rtpmp4vdepay ! mpeg4videoparse ! " +
                   decoder + sink_tail;
        }
        if (!c.empty()) {
            return "rtspsrc location=" + rtsp_url + " ! application/x-rtp,media=video ! decodebin ! videoconvert ! video/x-raw,format=BGR ! appsink name=vpsink max-buffers=1 drop=true";
        }
        return "";
    }

    // direct GStreamer appsink reader for rtsp_src.
    // why not cv::VideoCapture: OpenCV 4.6's GStreamer backend waits for the
    // pipeline state change with GST_CLOCK_TIME_NONE in open()/startPipeline(),
    // so a stream that never reaches PLAYING hangs the caller forever(and with
    // it pipeline stop/reload, which joins this thread). its failure teardown
    // also unrefs the pipeline without waiting for the NULL state, which can
    // abort inside libgstrtsp. this reader bounds every wait and tears down in
    // the documented order(set state NULL -> wait -> unref).
    class gst_rtsp_reader {
    public:
        ~gst_rtsp_reader() { close(); }

        bool is_open() const { return pipeline_ != nullptr; }

        // open the pipeline described by 'pipeline_desc'. its appsink must be
        // named 'vpsink' and deliver BGR frames. every wait is bounded.
        bool open(const std::string& pipeline_desc, std::string& error) {
            close();
            static std::once_flag gst_init_flag;
            std::call_once(gst_init_flag, []() { gst_init(nullptr, nullptr); });

            GError* gerr = nullptr;
            GstElement* pipeline = gst_parse_launch(pipeline_desc.c_str(), &gerr);
            if (pipeline == nullptr) {
                error = gerr ? std::string(gerr->message) : std::string("parse pipeline failed");
                if (gerr) g_error_free(gerr);
                return false;
            }
            if (gerr) {
                error = gerr->message;
                g_error_free(gerr);
                gst_object_unref(pipeline);
                return false;
            }
            GstElement* sink = gst_bin_get_by_name(GST_BIN(pipeline), "vpsink");
            if (sink == nullptr) {
                error = "appsink 'vpsink' not found in pipeline";
                gst_object_unref(pipeline);
                return false;
            }

            GstStateChangeReturn ret = gst_element_set_state(pipeline, GST_STATE_PLAYING);
            if (ret == GST_STATE_CHANGE_ASYNC) {
                // bounded wait for PLAYING. note: a failing pipeline often posts an
                // ERROR on the bus while its state change never completes - waiting
                // for the state change alone(OpenCV does this with GST_CLOCK_TIME_NONE)
                // would block for the full timeout or forever. poll the bus so an
                // error aborts the wait immediately.
                GstBus* bus = gst_element_get_bus(pipeline);
                const gint64 deadline = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
                bool reached_playing = false;
                error = "timed out waiting for PLAYING";
                while (true) {
                    GstState current = GST_STATE_NULL;
                    GstState pending = GST_STATE_VOID_PENDING;
                    GstStateChangeReturn sr = gst_element_get_state(pipeline, &current, &pending, 0);
                    if (sr == GST_STATE_CHANGE_FAILURE) {
                        error = "pipeline failed to start";
                        break;
                    }
                    if (current == GST_STATE_PLAYING) {
                        reached_playing = true;
                        break;
                    }
                    if (bus != nullptr) {
                        GstMessage* msg = gst_bus_timed_pop_filtered(bus, 0,
                                static_cast<GstMessageType>(GST_MESSAGE_ERROR | GST_MESSAGE_EOS | GST_MESSAGE_STATE_CHANGED));
                        if (msg != nullptr) {
                            if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
                                GError* e = nullptr;
                                gchar* dbg = nullptr;
                                gst_message_parse_error(msg, &e, &dbg);
                                if (e != nullptr) {
                                    error = e->message;
                                    g_error_free(e);
                                }
                                if (dbg != nullptr) g_free(dbg);
                                gst_message_unref(msg);
                                break;
                            }
                            if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS) {
                                error = "stream ended while starting";
                                gst_message_unref(msg);
                                break;
                            }
                            gst_message_unref(msg);
                            continue;
                        }
                    }
                    if (g_get_monotonic_time() >= deadline) {
                        break;
                    }
                    g_usleep(20 * 1000);
                }
                if (bus != nullptr) gst_object_unref(bus);
                if (!reached_playing) {
                    // tear down in the documented order; wait for NULL before unref.
                    gst_element_set_state(pipeline, GST_STATE_NULL);
                    gst_element_get_state(pipeline, nullptr, nullptr, 2 * GST_SECOND);
                    gst_object_unref(sink);
                    gst_object_unref(pipeline);
                    return false;
                }
            } else if (ret != GST_STATE_CHANGE_SUCCESS) {
                error = "pipeline failed to start";
                gst_element_set_state(pipeline, GST_STATE_NULL);
                gst_element_get_state(pipeline, nullptr, nullptr, 2 * GST_SECOND);
                gst_object_unref(sink);
                gst_object_unref(pipeline);
                return false;
            }

            pipeline_ = pipeline;
            sink_ = sink;
            // read the negotiated caps for width/height/fps.
            GstPad* pad = gst_element_get_static_pad(sink_, "sink");
            if (pad != nullptr) {
                GstCaps* caps = gst_pad_get_current_caps(pad);
                if (caps != nullptr) {
                    GstStructure* s = gst_caps_get_structure(caps, 0);
                    if (s != nullptr) {
                        gint w = 0, h = 0, num = 0, den = 1;
                        gst_structure_get_int(s, "width", &w);
                        gst_structure_get_int(s, "height", &h);
                        width_ = w;
                        height_ = h;
                        if (gst_structure_get_fraction(s, "framerate", &num, &den) && den > 0 && num > 0) {
                            fps_ = static_cast<double>(num) / den;
                        }
                    }
                    gst_caps_unref(caps);
                }
                gst_object_unref(pad);
            }
            return true;
        }

        // pull one frame. returns 1 frame read, 0 timeout(no frame yet),
        // -1 stream ended(EOS) or error.
        int read_frame(cv::Mat& frame, int timeout_ms) {
            if (sink_ == nullptr) return -1;
            GstSample* sample = gst_app_sink_try_pull_sample(GST_APP_SINK(sink_), static_cast<GstClockTime>(timeout_ms) * GST_MSECOND);
            if (sample == nullptr) {
                if (gst_app_sink_is_eos(GST_APP_SINK(sink_))) return -1;
                return 0;
            }
            GstCaps* caps = gst_sample_get_caps(sample);
            GstStructure* s = caps ? gst_caps_get_structure(caps, 0) : nullptr;
            int w = 0, h = 0;
            if (s != nullptr) {
                gst_structure_get_int(s, "width", &w);
                gst_structure_get_int(s, "height", &h);
            }
            GstBuffer* buf = gst_sample_get_buffer(sample);
            int rc = 0;
            GstMapInfo map_info;
            if (buf != nullptr && w > 0 && h > 0 && gst_buffer_map(buf, &map_info, GST_MAP_READ)) {
                cv::Mat view(h, w, CV_8UC3, map_info.data);
                view.copyTo(frame);
                gst_buffer_unmap(buf, &map_info);
                rc = 1;
                width_ = w;
                height_ = h;
            }
            gst_sample_unref(sample);
            return rc;
        }

        // tear down the pipeline. set state to NULL and wait(this bounds the
        // wait to 2s) before unref, so elements are not disposed while PLAYING.
        void close() {
            if (pipeline_ != nullptr) {
                gst_element_set_state(pipeline_, GST_STATE_NULL);
                gst_element_get_state(pipeline_, nullptr, nullptr, 2 * GST_SECOND);
            }
            if (sink_ != nullptr) {
                gst_object_unref(sink_);
                sink_ = nullptr;
            }
            if (pipeline_ != nullptr) {
                gst_object_unref(pipeline_);
                pipeline_ = nullptr;
            }
        }

        int width() const { return width_; }
        int height() const { return height_; }
        double fps() const { return fps_; }

    private:
        GstElement* pipeline_ = nullptr;
        GstElement* sink_ = nullptr;
        int width_ = 0;
        int height_ = 0;
        double fps_ = 0.0;
    };

} // namespace

namespace vp_nodes {
        
    vp_rtsp_src_node::vp_rtsp_src_node(std::string node_name, 
                                        int channel_index, 
                                        std::string rtsp_url, 
                                        float resize_ratio,
                                        std::string gst_decoder_name,
                                        int skip_interval,
                                        int frame_interval_ms,
                                        int reconnect_max): 
                                        vp_src_node(node_name, channel_index, resize_ratio),
                                        frame_interval_ms_(frame_interval_ms > 0 ? frame_interval_ms : 0),
                                        reconnect_max_(reconnect_max > 0 ? reconnect_max : 0),
                                        rtsp_url(rtsp_url), gst_decoder_name(gst_decoder_name), skip_interval(skip_interval) {
        assert(skip_interval >= 0 && skip_interval <= 9);
        this->gst_template = vp_utils::string_format(this->gst_template, rtsp_url.c_str(), gst_decoder_name.c_str());
        VP_INFO(vp_utils::string_format("[%s] [%s]", node_name.c_str(), gst_template.c_str()));
        this->initialized();
    }
    
    vp_rtsp_src_node::~vp_rtsp_src_node() {
        deinitialized();
    }
    
    // define how to read video from rtsp stream, create frame meta etc.
    // please refer to the implementation of vp_node::handle_run.
    void vp_rtsp_src_node::handle_run() {
        cv::Mat frame;
        int video_width = 0;
        int video_height = 0;
        int fps = 0;
        int skip = 0;
        // consecutive stream-open failure counter, reset on every successful open.
        int open_failures = 0;
        // whether the rtsp auth pre-check has run for this handle_run episode.
        bool prechecked = false;
        // video codec detected from the SDP of the pre-check. empty until known.
        std::string probe_codec;
        // stop this channel cleanly: end the handle loop and notify the dispatch
        // thread that the stream is over. after this, no GStreamer activity remains
        // on this node; the pipeline can still be stopped/reloaded normally.
        // alive is cleared first so the dispatch thread also exits instead of
        // parking on the (now empty) out_queue semaphore.
        auto stop_channel = [this]() {
            this->alive = false;
            this->out_queue.push(nullptr);
            this->out_queue_semaphore.signal();
        };
        // time-based frame sampling state.
        // last_emit_time: timestamp of the last emitted frame of this channel.
        // emit_first_after_open: when true, the next frame passing the skip check
        // is emitted immediately, regardless of frame_interval_ms. used to emit
        // the first frame right after a (re)connection.
        auto last_emit_time = std::chrono::steady_clock::now();
        bool emit_first_after_open = true;
        // direct GStreamer reader(see gst_rtsp_reader above); avoids OpenCV's
        // unbounded state-change wait and unsafe teardown.
        gst_rtsp_reader reader;
        while(alive) {
            // check if need work
            gate.knock();

            // one-shot rtsp auth pre-check, run after start() so it never blocks
            // build. a definitive auth rejection stops the channel immediately
            // (retrying cannot fix bad credentials, and hammering open() against a
            // rejecting camera can crash inside GStreamer teardown).
            if (!prechecked) {
                prechecked = true;
                std::string probe_detail;
                const rtsp_probe_result probe = probe_rtsp_auth(this->rtsp_url, probe_detail, probe_codec);
                if (probe == rtsp_probe_result::rejected) {
                    VP_ERROR(vp_utils::string_format("[%s] rtsp pre-check failed: %s. channel stops itself without opening GStreamer.",
                                    node_name.c_str(), probe_detail.c_str()));
                    stop_channel();
                    return;
                }
                if (probe == rtsp_probe_result::ok) {
                    VP_INFO(vp_utils::string_format("[%s] rtsp pre-check passed(%s), video codec: %s.",
                                    node_name.c_str(), probe_detail.c_str(),
                                    probe_codec.empty() ? "unknown" : probe_codec.c_str()));
                } else {
                    VP_WARN(vp_utils::string_format("[%s] rtsp pre-check inconclusive(%s), falling back to the reopen loop.",
                                    node_name.c_str(), probe_detail.c_str()));
                }
                if (!probe_codec.empty()) {
                    // the default template is h264-only(depayloader/parser are codec
                    // specific), so rebuild the decode chain for the detected codec.
                    this->gst_template = probe_build_gst_template(probe_codec, this->rtsp_url, this->gst_decoder_name);
                    VP_INFO(vp_utils::string_format("[%s] gst pipeline: %s", node_name.c_str(), this->gst_template.c_str()));
                }
            }

            // try to open capture
            if (!reader.is_open()) {
                video_width = video_height = fps = 0;
                original_width = original_height = original_fps = 0;
                std::string open_error;
                if (!reader.open(this->gst_template, open_error)) {
                    // the codec may have been unknown when the channel started(camera
                    // was offline at pre-check). re-probe so a late-appearing camera
                    // still gets a matching depayloader chain, and stop early if the
                    // probe finally reveals an auth rejection.
                    if (probe_codec.empty()) {
                        std::string re_detail;
                        std::string re_codec;
                        const rtsp_probe_result re = probe_rtsp_auth(this->rtsp_url, re_detail, re_codec);
                        if (re == rtsp_probe_result::rejected) {
                            VP_ERROR(vp_utils::string_format("[%s] rtsp pre-check failed on retry: %s. channel stops itself.",
                                            node_name.c_str(), re_detail.c_str()));
                            stop_channel();
                            return;
                        }
                        if (re == rtsp_probe_result::ok && !re_codec.empty()) {
                            probe_codec = re_codec;
                            this->gst_template = probe_build_gst_template(probe_codec, this->rtsp_url, this->gst_decoder_name);
                            VP_INFO(vp_utils::string_format("[%s] video codec detected on retry: %s, gst pipeline: %s",
                                            node_name.c_str(), probe_codec.c_str(), this->gst_template.c_str()));
                        }
                    }
                    open_failures++;
                    const int limit = reconnect_max_.load();
                    if (open_failures > limit) {
                        // reconnect limit exceeded: stop this channel instead of
                        // retrying forever. 'limit' reconnects are attempted after
                        // the initial open failure(limit+1 open attempts in total).
                        VP_ERROR(vp_utils::string_format("[%s] stream open failed %d times in a row(reconnect limit %d), channel stops itself. check rtsp_url / network / camera status.",
                                        node_name.c_str(), open_failures, limit));
                        stop_channel();
                        return;
                    }
                    VP_WARN(vp_utils::string_format("[%s] open rtsp failed(attempt %d of %d, reason: %s), retry in 500ms...",
                                    node_name.c_str(), open_failures, limit + 1, open_error.c_str()));
                    // reader.open() has already torn the failed pipeline down(set
                    // state NULL -> bounded wait -> unref), just back off before the
                    // next attempt.
                    std::this_thread::sleep_for(std::chrono::milliseconds(500));
                    continue;
                }
                // stream (re)opened: reset the failure counter, the skip state and
                // the time-based sampling state so the first frame of the new
                // connection is emitted without waiting.
                open_failures = 0;
                skip = 0;
                last_emit_time = std::chrono::steady_clock::now();
                emit_first_after_open = true;
            }

            // video properties(negotiated caps of the appsink)
            if (video_width == 0 || video_height == 0 || fps == 0) {
                video_width = reader.width();
                video_height = reader.height();
                fps = static_cast<int>(reader.fps());
                if (fps <= 0) fps = 25;

                original_fps = fps;
                original_width = video_width;
                original_height = video_height;

                // set true fps because skip some frames
                fps = fps / (skip_interval + 1);
            }
            // stream_info_hooker activated if need
            vp_stream_info stream_info {channel_index, original_fps, original_width, original_height, to_string()};
            invoke_stream_info_hooker(node_name, stream_info);

            const int read_rc = reader.read_frame(frame, 500);
            if (read_rc == 0) {
                // no frame within 500ms: loop to re-check alive/gate.
                continue;
            }
            if (read_rc < 0) {
                // stream ended(EOS) or read error: drop the reader so the next
                // loop iteration reconnects(and a failed reopen counts toward the
                // reconnect limit).
                VP_WARN(vp_utils::string_format("[%s] rtsp stream ended or errored, reconnecting...", node_name.c_str()));
                reader.close();
                continue;
            }
            if (frame.empty()) {
                continue;
            }

            // need skip
            if (skip < skip_interval) {
                skip++;
                continue;
            }
            skip = 0;

            // time-based frame sampling: emit the frame only when 'frame_interval_ms'
            // has elapsed since the last emitted frame. 0(or negative) disables this
            // check and every frame passing the skip check is emitted. read the atomic
            // once per frame so runtime updates via set_frame_interval_ms(...) take
            // effect from the next frame.
            const int interval_ms = frame_interval_ms_.load();
            if (interval_ms > 0 && !emit_first_after_open) {
                const auto now = std::chrono::steady_clock::now();
                const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_emit_time).count();
                if (elapsed_ms < interval_ms) {
                    // frame dropped by time-based sampling
                    continue;
                }
            }

            cv::Mat resize_frame;
            if (this->resize_ratio != 1.0f) {                 
                cv::resize(frame, resize_frame, cv::Size(), resize_ratio, resize_ratio);
            }
            else {
                resize_frame = frame.clone(); // clone!;
            }
            // set true size because resize
            video_width = resize_frame.cols;
            video_height = resize_frame.rows;
            
            this->frame_index++;
            // create frame meta
            auto out_meta = 
                std::make_shared<vp_objects::vp_frame_meta>(resize_frame, this->frame_index, this->channel_index, video_width, video_height, fps);

            if (out_meta != nullptr) {
                this->out_queue.push(out_meta);
                
                // handled hooker activated if need
                if (this->meta_handled_hooker) {
                    meta_handled_hooker(node_name, out_queue.size(), out_meta);
                }

                // important! notify consumer of out_queue in case it is waiting.
                this->out_queue_semaphore.signal();
                VP_DEBUG(vp_utils::string_format("[%s] after handling meta, out_queue.size()==>%d", node_name.c_str(), out_queue.size()));
            }  

            // update time-based sampling state: this frame is now the last emitted one.
            last_emit_time = std::chrono::steady_clock::now();
            emit_first_after_open = false;
        }

        reader.close();
        // send dead flag for dispatch_thread
        this->out_queue.push(nullptr);
        this->out_queue_semaphore.signal();    
    }

    // return stream url
    std::string vp_rtsp_src_node::to_string() {
        return rtsp_url;
    }

    // update the time-based frame sampling interval(in milliseconds) at runtime.
    // a frame is emitted only when 'frame_interval_ms' has elapsed since the last
    // emitted frame of this channel, takes effect from the next frame.
    // negative value is treated as 0(disabled).
    void vp_rtsp_src_node::set_frame_interval_ms(int frame_interval_ms) {
        frame_interval_ms_.store(frame_interval_ms > 0 ? frame_interval_ms : 0);
    }

    // get current time-based frame sampling interval(in milliseconds), 0 means disabled.
    int vp_rtsp_src_node::get_frame_interval_ms() const {
        return frame_interval_ms_.load();
    }

    // update the max reconnect attempts at runtime. when the number of consecutive
    // stream-open failures exceeds this limit, the channel stops itself. takes
    // effect from the next open failure. negative value is treated as 0(no reconnect).
    void vp_rtsp_src_node::set_reconnect_max(int reconnect_max) {
        reconnect_max_.store(reconnect_max > 0 ? reconnect_max : 0);
    }

    // get current max reconnect attempts.
    int vp_rtsp_src_node::get_reconnect_max() const {
        return reconnect_max_.load();
    }
}