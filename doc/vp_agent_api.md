# vp_agent:HTTP 控制面服务

`vp_agent` 是 VideoPipe 的 HTTP 控制面服务:把 `vp_pipeline_runner`(配置化流程的构建/启动/热重载/运行时调参)包成 REST API,供业务网关(如 FastapiAdmin/FastAPI)转发调用。视频数据面仍完全在 C++ 进程内,HTTP 只承载低频控制命令。

## 架构位置

```
FastapiAdmin 前端(画布/表单)
   │ /api/v1/pipeline/...
   ▼
FastAPI 业务网关(RBAC、MySQL 配置持久化、审计)
   │ httpx 转发控制命令
   ▼
vp_agent(cpp-httplib,默认 127.0.0.1:9100)
   │ 进程内直调
   ▼
vp_pipeline_agent → vp_pipeline_runner → 各节点(rtsp_src 抽帧等)
```

## 编译与启动

```bash
cd build && cmake .. && make vp_agent -j
./vp_agent [port] [host]        # 默认 9100 127.0.0.1
```

生产建议只绑定 127.0.0.1,由业务网关同机转发;不要直接暴露公网。

## REST API

所有响应为 JSON;错误响应形如 `{"error": "..."}`。

| 方法 | 路径 | 说明 | 成功 |
|---|---|---|---|
| GET | `/api/health` | 健康检查 | 200 `{"status":"ok"}` |
| GET | `/api/node-types` | 已注册节点类型列表(前端参数表单的数据源) | 200 字符串数组 |
| GET | `/api/pipelines` | 列出所有流程 | 200 `[{id,name,running,node_count}]` |
| POST | `/api/pipelines` | 创建并启动流程 | 201 `{"id","status":"created"}` |
| GET | `/api/pipelines/{id}` | 流程详情(含当前配置与节点清单) | 200 |
| PUT | `/api/pipelines/{id}` | 热重载:校验新配置,通过才停旧起新 | 200 `{"id","status":"updated"}` |
| DELETE | `/api/pipelines/{id}` | 停止并移除流程 | 200 `{"id","status":"deleted"}` |
| PATCH | `/api/pipelines/{id}/nodes/{node_id}/params` | 运行时调参,立即生效 | 200 `{"id","node_id","status":"updated"}` |

错误码约定:参数/配置非法 400,资源不存在 404,创建重复 id 409。
**PUT 传入非法配置不会停掉正在运行的流程**(runner 先校验后切换)。

### 请求示例

创建流程(config 格式见 [pipeline_config.md](pipeline_config.md)):

```bash
curl -X POST http://127.0.0.1:9100/api/pipelines \
  -H 'Content-Type: application/json' \
  -d '{
    "id": "camera_01",
    "config": {
      "name": "rtsp_day_night_sampling",
      "nodes": [
        {"id": "src_0", "type": "rtsp_src",
         "params": {"rtsp_url": "rtsp://...", "frame_interval_ms": 1000}},
        {"id": "osd_0", "type": "osd"}
      ],
      "edges": [{"from": "src_0", "to": "osd_0"}]
    }
  }'
```

运行时调参(如白天/夜间抽帧间隔切换):

```bash
curl -X PATCH http://127.0.0.1:9100/api/pipelines/camera_01/nodes/src_0/params \
  -H 'Content-Type: application/json' \
  -d '{"key": "frame_interval_ms", "value": 2000}'
```

当前支持运行时更新的参数:`rtsp_src.frame_interval_ms`、`rtsp_src.reconnect_max`(其他节点未注册 updater,返回 400)。
扩展方式见 [pipeline_config.md 第 5 节](pipeline_config.md)。

## 代码结构

| 文件 | 职责 |
|---|---|
| `services/vp_agent/vp_pipeline_agent.h/.cpp` | 多流程管理:`map<id, vp_pipeline_runner>`,增删改查与调参,全部加锁 |
| `services/vp_agent/main.cpp` | cpp-httplib 路由、JSON 解析、状态码与 CORS |

## 与 FastapiAdmin 对接(已实现)

- FastapiAdmin 的 `pipeline` 业务模块:MySQL 表 `vp_pipeline` 保存流程标识、名称、`config` JSON 与状态,
  控制面命令(启动/停止/热重载/调参)通过 httpx 转发到 `vp_agent`,不在 FastAPI 内重复实现流程逻辑;
- 前端画布位于 `frontend/web/src/views/module_pipeline/pipeline/designer.vue`,
  使用 Vue Flow 拖拽节点与连线,导出的 JSON 即 POST/PUT 的 `config` 字段;
- 节点参数表单由 `designer/catalog.ts` 的节点目录与 `GET /api/v1/pipeline/node-types` 共同驱动;
- `vp_agent` 与 FastAPI 同机部署,只绑 127.0.0.1。
