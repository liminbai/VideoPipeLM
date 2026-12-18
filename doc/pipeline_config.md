# 配置化流程(Pipeline as Config)

把节点流程从 C++ 代码里搬到 JSON 配置文件:同一份配置既能给前端画布渲染(节点/连线/参数表单),
也能被 `vp_pipeline_runner` 解析并启动生效,不需要为每条流程重新编译。

> 通过 HTTP 远程驱动流程(供业务网关/前端调用)见 [vp_agent_api.md](vp_agent_api.md)。

## 1. 快速体验

```bash
# 编译(库源文件使用 GLOB,新增文件后需要重新执行 cmake)
cd build && cmake .. && make video_pipe config_pipeline_sample -j

# 运行示例配置(样本视频 + 人脸检测/特征编码/OSD + 屏幕输出)
./bin/config_pipeline_sample ../samples/configs/example_pipeline.json

# RTSP 抽帧示例(注意把地址替换成实际可用的流)
./bin/config_pipeline_sample ../samples/configs/example_rtsp_pipeline.json
```

`config_pipeline_sample` 启动后支持交互命令:

```
update src_0 frame_interval_ms 2000   # 运行时改参,不重启流程
reload ./configs/new.json             # 校验通过才切换;非法配置不会停掉当前流程
<空行>                                 # 退出
```

## 2. 配置文件格式

```json
{
  "name": "rtsp_day_night_sampling",
  "nodes": [
    { "id": "src_0", "type": "rtsp_src",
      "params": { "channel_index": 0, "rtsp_url": "rtsp://...",
                  "resize_ratio": 0.5, "skip_interval": 2, "frame_interval_ms": 1000 } },
    { "id": "det_0", "type": "yunet_face_detector",
      "params": { "model_path": "./models/face.yml", "score_threshold": 0.7 } },
    { "id": "osd_0", "type": "osd" },
    { "id": "des_0", "type": "rtmp_des",
      "params": { "channel_index": 0, "rtmp_url": "rtmp://..." } }
  ],
  "edges": [
    { "from": "src_0", "to": "det_0" },
    { "from": "det_0", "to": "osd_0" },
    { "from": "osd_0", "to": "des_0" }
  ]
}
```

- `id`:节点唯一标识,也是 `update_node_param` / `get_node` 的键。
- `type`:节点类型(见下方注册表),对应 `vp_node_factory` 里的注册项。
- `params`:节点构造参数,缺省项取节点构造函数的默认值。
- `edges`:数据流向,`from` 的输出连接到 `to`;同一节点可有多个前驱(如多路源汇入一个检测节点)。
- 布局坐标等纯前端信息可以放在节点对象里,后端会忽略。

加载阶段会做完整校验,任何错误都会返回可读的 `error`:
根必须是对象、`nodes` 必须是数组、id 唯一且非空、type 必须已注册、边的两端必须存在、
不能自环、不能有环、src 节点不能有前驱、des 节点不能有后继、流程至少包含一个 src 节点。

## 3. 内置节点类型与参数

| type | 对应节点 | 必填 params | 可选 params(默认值见构造函数) |
|---|---|---|---|
| `rtsp_src` | `vp_rtsp_src_node` | `rtsp_url` | `channel_index`、`resize_ratio`、`gst_decoder_name`、`skip_interval`、`frame_interval_ms`、`reconnect_max` |
| `file_src` | `vp_file_src_node` | `file_path` | `channel_index`、`resize_ratio`、`cycle`、`gst_decoder_name`、`skip_interval` |
| `image_src` | `vp_image_src_node` | `port_or_location` | `channel_index`、`interval`、`resize_ratio`、`cycle`、`gst_decoder_name` |
| `screen_des` | `vp_screen_des_node` | — | `channel_index`、`osd`、`display_w_h` |
| `rtmp_des` | `vp_rtmp_des_node` | `rtmp_url` | `channel_index`、`resolution_w_h`、`bitrate`、`osd`、`gst_encoder_name` |
| `file_des` | `vp_file_des_node` | `save_dir` | `channel_index`、`name_prefix`、`max_duration_for_single_file`、`resolution_w_h`、`bitrate`、`osd`、`gst_encoder_name` |
| `image_des` | `vp_image_des_node` | — | `channel_index`、`location`、`interval`、`resolution_w_h`、`osd`、`gst_encoder_name` |
| `osd` | `vp_osd_node` | — | `font` |
| `split` | `vp_split_node` | — | `split_with_channel_index`、`split_with_deep_copy` |
| `yunet_face_detector` | `vp_yunet_face_detector_node` | `model_path` | `score_threshold`、`nms_threshold`、`top_k` |
| `sface_feature_encoder` | `vp_sface_feature_encoder_node` | `model_path` | — |
| `yolo_detector` | `vp_yolo_detector_node` | `model_path` | `model_config_path`、`labels_path`、`input_width`、`input_height`、`batch_size`、`class_id_offset`、`score_threshold`、`confidence_threshold`、`nms_threshold`、`scale`、`mean`、`std`、`swap_rb` |
| `trt_yolov8_detector` | `vp_trt_yolov8_detector` | `model_path` | `labels_path` |

> `labels_path` 支持两种写法:标签文本文件路径(每行一个标签),或直接输入逗号分隔的标签名(支持中英文逗号,如 `person, car, dog`)。文件打不开时自动按内联标签解析。


尺寸类参数是对象,如 `"resolution_w_h": {"width": 1280, "height": 720}`;
`mean`/`std` 是 1~4 个数字的数组,如 `[0, 0, 0]`。

`rtsp_src.gst_decoder_name` 在 FastapiAdmin 画布中为下拉选择,选项来自系统数据字典
`vp_gst_decoder`(系统管理 → 字典管理)。默认值 `avdec_h264` 是 C++ 端的
"按流编码自动选择"哨兵(H265 流会自动改用 `avdec_h265`);也可以明确指定
FFmpeg 软解或 NVIDIA NVDEC 硬解(如 `nvh264dec`/`nvh265dec`,需已安装 nvcodec
并保证解码器与相机实际编码匹配)。

`trt_yolov8_detector` 仅在 CMake 以 `-DVP_WITH_TRT=ON` 构建时注册(TensorRT 引擎,
`model_path` 指向 `trt_yolov8_wts_2_engine` 生成的 `.engine` 文件,引擎与 TensorRT 版本/GPU 绑定)。
`vp_data` 等可选依赖(Paddle、LLM、Kafka)相关的节点没有内置注册,
确认环境已开启对应 CMake 选项后可按需追加注册,见第 5 节。

## 4. C++ 使用方式

```cpp
#include "nodes/vp_pipeline_runner.h"

vp_nodes::vp_pipeline_runner runner;
std::string error;
if (!runner.load_config_from_file("./pipelines/demo.json", error)) {
    VP_WARN(error);
    return -1;
}
if (!runner.start(error)) {          // build + start
    VP_WARN(error);
    return -1;
}

// 运行时改参,立即生效,无需重启
runner.update_node_param("src_0", "frame_interval_ms", 2000, error);

// 校验并热加载新配置,非法配置不会停掉正在运行的流程
runner.reload_from_file("./pipelines/demo_v2.json", error);

runner.stop();                        // 停 src、逐级 detach、销毁节点
```

`vp_pipeline_runner` 的公开方法均加锁,可跨线程调用(例如 HTTP 服务线程改参/重载,
业务线程查询节点):

- `load_config_from_file/string`、`build`、`start`、`stop`、`reload`、`reload_from_file`
- `update_node_param(node_id, key, json_value, error)`:当前支持
  `rtsp_src.frame_interval_ms` 与 `rtsp_src.reconnect_max`;更新从下一帧/下一次打开
  失败开始生效。
- `get_node` / `get_nodes` / `get_pipeline_name` / `is_running`

**源节点打开失败的重试行为**:file/udp/rtmp/image 四个 src 节点仍基于 OpenCV 读取,
打开流失败时每次重试间隔 500ms,且重试前会先 `release()` 清理失败尝试残留的
GStreamer 管线(早期版本以无间隔紧循环重试,残留元素会在后续 `open()` 的内部清理中
死锁,导致节点线程永久卡死、`stop()`/重载的 join 无限阻塞)。

**rtsp_src 改用直接 GStreamer 读取(appsink)**:`vp_rtsp_src_node` 不再使用
`cv::VideoCapture`——OpenCV 4.6 的 GStreamer 后端在 `open()` 里用
`gst_element_get_state(..., GST_CLOCK_TIME_NONE)` 无限等待状态切换(失败管线永不
到达 PLAYING 时即永久挂死),且失败清理时不等待 NULL 状态就直接 unref(可能在
libgstrtsp 中 abort)。现在用自带的 `gst_rtsp_reader`(GStreamer appsink,管线模板
末尾固定为 `... ! videoconvert ! video/x-raw,format=BGR ! appsink name=vpsink
max-buffers=1 drop=true`):打开时**轮询 bus、发现 ERROR 立即失败**并设 10s 上限,
读帧带 500ms 超时(可响应 stop),关闭时按 `set_state(NULL) → 等待(≤2s) → unref`
的正确顺序释放。若要把自定义解码链写进 `gst_decoder_name`/模板,注意 appsink 的
`name=vpsink` 与 BGR 输出必须保留。

**rtsp_src 的启动前探测与重联上限**:
- 进入 GStreamer 打开循环前,先用原生 socket 做一次 RTSP 探测:解析 URL 里的
  `user:pass@` 凭据,对相机发 DESCRIBE(支持 Basic/Digest 认证),并从返回的 SDP 中
  解析视频编码(`a=rtpmap:... H264/H265/...`),据此生成匹配的 GStreamer 解码链
  (`H264 → rtph264depay!h264parse!avdec_h264`,`H265/HEVC → rtph265depay!h265parse!avdec_h265`,
  `MPEG4 → rtpmp4vdepay!mpeg4videoparse!avdec_mpeg4`,未知编码回退 `decodebin`)。
  默认模板是 H.264 专用的,若相机是 H.265 且不做探测会表现为 `not-linked` 打开失败。
- 探测发现认证被拒(401)或其它明确的服务器拒绝时,不再进入 GStreamer 循环,直接打印
  ERROR 并停止本通道(避免对拒绝型相机反复 open 触发 GStreamer 清理崩溃)。
- 连接失败/超时属于临时问题,照常进入重联循环;若启动时相机离线没能拿到 SDP,
  每次重试会再探测一次,拿到编码后自动切换模板。
- `reconnect_max`(默认 3):流打开失败后允许的重联次数;连续打开失败超过该值
  (即首开 + 3 次重联共 4 次尝试)后停止该通道(线程退出、不再产生 GStreamer 活动),
  日志打印 ERROR;可在参数里配置,也可运行时 PATCH 更新。`0` 表示不重联。
- 注意:达到重联上限后通道自停,但管线对象仍处于"运行中"直到上层 stop/delete/reload;
  需要时由 FastapiAdmin 侧点"停止/运行"重新拉起。

**关于 GStreamer 清理崩溃(历史背景)**:旧实现基于 OpenCV 时,每次失败 `open()` 的
内部清理会 unref 一个处于 PLAYING 状态的 rtspsrc 管线,命中 libgstrtsp 的 finalize
缺陷(日志特征 `g_mutex_clear() called on uninitialised or locked mutex` → abort),
或永久挂在 `gst_element_get_state`。rtsp_src 改为直接 GStreamer reader 后,等待全部
有界、按序 teardown,这两类问题在 rtsp_src 上已消除;其余仍用 OpenCV 的 src 节点
保留 `scripts/run_vp_agent.sh` 守护脚本(崩溃 1s 自动拉起)作为兜底。

## 5. 扩展:注册自定义节点

所有注册集中在 `vp_node_factory.cpp` 的 `vp_register_builtin_node_types()`:

```cpp
factory.register_node_type("my_node",
    [](const std::string& node_name, const nlohmann::json& params) -> std::shared_ptr<vp_node> {
        return std::make_shared<vp_my_node>(
            node_name,
            param(params, "required_or_not", "default value"),
            required_param(params, "model_path"));   // 缺失时抛异常,create() 会捕获并返回 nullptr
    },
    // 可选:运行时参数更新器,返回 false 表示该 key 不支持运行时更新
    [](vp_node* node, const std::string& key, const nlohmann::json& value) -> bool {
        auto* my_node = dynamic_cast<vp_my_node*>(node);
        if (my_node && key == "threshold") {
            my_node->set_threshold(value.get<float>());
            return true;
        }
        return false;
    });
```

- 新节点构造函数必须能由参数创建。
- 想要支持运行时改参,节点提供线程安全的 setter(原子变量/锁),并在 updater 里调用。
- 若节点是 src 类型,`node_type()` 必须返回 `vp_node_type::SRC`,runner 才会启动它。

## 6. 可视化前端(FastapiAdmin 已接入)

FastapiAdmin 已提供基于 Vue Flow 的管线画布,入口在「视频管线 → 流程管理」页:
工具栏的「新建画布」按钮(新建)或行内「画布」按钮(编辑),路由均为 `/pipeline/designer`
(画布菜单项本身已从主菜单隐藏,仅保留路由注册;前端源码在
`frontend/web/src/views/module_pipeline/pipeline/designer.vue` 及同目录 `designer/`):

- 从左侧节点库拖拽(或点击)添加节点,在画布上拖动节点、从输出端点拖线到下游节点;
  选中节点后在右侧面板编辑参数。连线时会阻止自环、重复连线、`src` 接上游、`des` 接下游与环。
- 节点类型可用性来自 `GET /api/v1/pipeline/node-types`(FastapiAdmin 转发
  `vp_agent` 的 `/api/node-types`);节点的中文名称、图标、参数表单位于
  `designer/catalog.ts`,与 `vp_node_factory` 的内置参数表对应。`vp_agent` 已注册但
  目录未收录的自定义类型也会出现在节点库中,参数以 JSON 编辑。
- 导出的 JSON 与第 2 节一致,节点上额外带 `position:{x,y}` 供画布还原布局;
  C++ 端会忽略该字段,因此可直接用于 `POST/PUT /api/pipelines`。
- 「保存」只写入 FastapiAdmin 的 MySQL;「保存并下发」会通过 HTTP 调用
  `vp_agent`:运行中的管线走 PUT 热重载,未运行或新建的管线随后启动。
  刷新页面时页面使用 `?id=` 恢复正在编辑的管线。
