#include <csignal>
#include <cstdlib>
#include <execinfo.h>
#include <iostream>
#include <string>
#include <unistd.h>

#include "httplib.h"
#include "../../nodes/vp_node_factory.h"
#include "../../utils/logger/vp_logger.h"
#include "../../utils/vp_utils.h"
#include "vp_pipeline_agent.h"

/*
* ## vp_agent ##
* HTTP control-plane service for VideoPipe pipelines.
* it wraps vp_pipeline_agent(multi-pipeline manager over vp_pipeline_runner)
* with a small REST API, so a business gateway(e.g. FastapiAdmin/FastAPI)
* can drive the C++ pipeline runtime over HTTP.
*
* usage:
*   ./vp_agent [port] [host]
*   default: port 9100, host 127.0.0.1
*
* REST API:
*   GET    /api/health
*   GET    /api/node-types
*   GET    /api/pipelines
*   POST   /api/pipelines                                  body: {"id": "...", "config": {...}}
*   GET    /api/pipelines/{id}
*   PUT    /api/pipelines/{id}                             body: {"config": {...}}
*   DELETE /api/pipelines/{id}
*   PATCH  /api/pipelines/{id}/nodes/{node_id}/params      body: {"key": "...", "value": ...}
*/

namespace {

    // crash handler: dump a backtrace to stderr before dying, so crashes inside
    // GStreamer/OpenCV (e.g. the rtspsrc teardown race triggered by repeatedly
    // failing stream opens) can be diagnosed from the agent log. the default
    // handler is restored and the signal re-raised, keeping normal exit semantics.
    void crash_handler(int sig) {
        void* frames[64];
        int n = backtrace(frames, 64);
        const char* sig_name = (sig == SIGSEGV) ? "SIGSEGV" :
                               (sig == SIGABRT) ? "SIGABRT" :
                               (sig == SIGBUS)  ? "SIGBUS"   :
                               (sig == SIGILL)  ? "SIGILL"   : "SIGFPE";
        fprintf(stderr, "\n[vp_agent] fatal signal %d (%s), backtrace (%d frames):\n", sig, sig_name, n);
        fflush(stderr);
        backtrace_symbols_fd(frames, n, STDERR_FILENO);
        fflush(stderr);
        std::signal(sig, SIG_DFL);
        std::raise(sig);
    }

    void set_cors(httplib::Response& res) {
        res.set_header("Access-Control-Allow-Origin", "*");
        res.set_header("Access-Control-Allow-Methods", "GET, POST, PUT, PATCH, DELETE, OPTIONS");
        res.set_header("Access-Control-Allow-Headers", "Content-Type");
    }

    void respond_json(httplib::Response& res, int status, const nlohmann::json& body) {
        set_cors(res);
        res.set_content(body.dump(2), "application/json");
        res.status = status;
    }

    void respond_error(httplib::Response& res, int status, const std::string& message) {
        respond_json(res, status, {{"error", message}});
    }

    // parse request body as json, respond 400 and return false on failure.
    bool parse_body(const httplib::Request& req, nlohmann::json& out, httplib::Response& res) {
        try {
            out = nlohmann::json::parse(req.body);
            return true;
        } catch (const std::exception& e) {
            respond_error(res, 400, vp_utils::string_format("invalid json body: %s", e.what()));
            return false;
        }
    }

} // namespace

int main(int argc, char** argv) {
    VP_SET_LOG_INCLUDE_CODE_LOCATION(false);
    VP_SET_LOG_INCLUDE_THREAD_ID(false);
    VP_LOGGER_INIT();

    std::signal(SIGSEGV, crash_handler);
    std::signal(SIGABRT, crash_handler);
    std::signal(SIGBUS, crash_handler);
    std::signal(SIGILL, crash_handler);

    int port = (argc > 1) ? std::atoi(argv[1]) : 9100;
    std::string host = (argc > 2) ? argv[2] : "127.0.0.1";

    httplib::Server svr;

    /************************ health & meta ************************/
    svr.Get("/api/health", [](const httplib::Request&, httplib::Response& res) {
        respond_json(res, 200, {{"status", "ok"}});
    });

    svr.Get("/api/node-types", [](const httplib::Request&, httplib::Response& res) {
        respond_json(res, 200, vp_agent::vp_pipeline_agent::instance().node_types());
    });

    /************************ pipelines ************************/
    svr.Get("/api/pipelines", [](const httplib::Request&, httplib::Response& res) {
        respond_json(res, 200, vp_agent::vp_pipeline_agent::instance().list_pipelines());
    });

    svr.Post("/api/pipelines", [](const httplib::Request& req, httplib::Response& res) {
        nlohmann::json body;
        if (!parse_body(req, body, res)) {
            return;
        }
        std::string id = body.value("id", "");
        if (id.empty() || !body.contains("config")) {
            respond_error(res, 400, "body must contain 'id'(string) and 'config'(object).");
            return;
        }
        std::string error;
        if (!vp_agent::vp_pipeline_agent::instance().create_pipeline(id, body["config"], error)) {
            int status = (error.find("already exists") != std::string::npos) ? 409 : 400;
            respond_error(res, status, error);
            return;
        }
        respond_json(res, 201, {{"id", id}, {"status", "created"}});
    });

    // path params: {id}
    svr.Get(R"(/api/pipelines/([^/]+))", [](const httplib::Request& req, httplib::Response& res) {
        std::string id = req.matches[1];
        nlohmann::json out;
        std::string error;
        if (!vp_agent::vp_pipeline_agent::instance().get_pipeline(id, out, error)) {
            respond_error(res, 404, error);
            return;
        }
        respond_json(res, 200, out);
    });

    svr.Put(R"(/api/pipelines/([^/]+))", [](const httplib::Request& req, httplib::Response& res) {
        std::string id = req.matches[1];
        nlohmann::json body;
        if (!parse_body(req, body, res)) {
            return;
        }
        if (!body.contains("config") || !body["config"].is_object()) {
            respond_error(res, 400, "body must contain 'config'(object).");
            return;
        }
        std::string error;
        if (!vp_agent::vp_pipeline_agent::instance().update_pipeline_config(id, body["config"], error)) {
            int status = (error.find("not found") != std::string::npos) ? 404 : 400;
            respond_error(res, status, error);
            return;
        }
        respond_json(res, 200, {{"id", id}, {"status", "updated"}});
    });

    svr.Delete(R"(/api/pipelines/([^/]+))", [](const httplib::Request& req, httplib::Response& res) {
        std::string id = req.matches[1];
        std::string error;
        if (!vp_agent::vp_pipeline_agent::instance().delete_pipeline(id, error)) {
            respond_error(res, 404, error);
            return;
        }
        respond_json(res, 200, {{"id", id}, {"status", "deleted"}});
    });

    /************************ node params ************************/
    svr.Patch(R"(/api/pipelines/([^/]+)/nodes/([^/]+)/params)", [](const httplib::Request& req, httplib::Response& res) {
        std::string id = req.matches[1];
        std::string node_id = req.matches[2];
        nlohmann::json body;
        if (!parse_body(req, body, res)) {
            return;
        }
        if (!body.contains("key") || !body["key"].is_string() || !body.contains("value")) {
            respond_error(res, 400, "body must contain 'key'(string) and 'value'(any).");
            return;
        }
        std::string error;
        if (!vp_agent::vp_pipeline_agent::instance().update_node_param(id, node_id, body["key"].get<std::string>(), body["value"], error)) {
            int status = (error.find("not found") != std::string::npos) ? 404 : 400;
            respond_error(res, status, error);
            return;
        }
        respond_json(res, 200, {{"id", id}, {"node_id", node_id}, {"status", "updated"}});
    });

    // CORS preflight
    svr.Options("/api/:handler", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        res.status = 204;
    });

    svr.set_logger([](const httplib::Request& req, const httplib::Response& res) {
        VP_INFO(vp_utils::string_format("[vp_agent] %s %s -> %d", req.method.c_str(), req.path.c_str(), res.status));
    });

    VP_INFO(vp_utils::string_format("[vp_agent] listening on %s:%d", host.c_str(), port));
    if (!svr.listen(host.c_str(), port)) {
        VP_WARN(vp_utils::string_format("[vp_agent] listen failed on %s:%d", host.c_str(), port));
        return -1;
    }
    return 0;
}