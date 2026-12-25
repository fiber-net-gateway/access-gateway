# Access Server

`access-server` 是 Java `../ploto-gateway/ploto-unified-access` 配置和请求执行
能力的 C++23 迁移目标。`../ploto-gateway/unified-access-server` 只作为进程装配和
部署参数参考。

实现直接复用 `third_party/fiber-gateway-cpp` 子模块的 `fiber_lib`、JSON、脚本、
connection pool，以及 Nacos、CAT、Prometheus 组件。迁移不要求这些基础设施与 Java
`fiber-net-gateway` 内部实现兼容；兼容性只在统一接入配置和最终请求结果边界验收。

## 当前状态

当前完成应用脚手架、项目配置 codec、Host/Path 不可变路由快照、RESPONSE 执行内核，
以及 PROXY 请求、普通响应和 WebSocket 101 tunnel：

- CMake 已注册 `fiber_app_access_server`，产物名为 `access-server`；
- 已注册离线 `fiber_app_access_gateway_validator`，产物名为
  `access-gateway-validator`；它复用相同 codec、脚本编译和 compiled model，按版本化
  stdin/stdout JSON 协议为 Console 提供 fail-closed 权威校验，且不连接 Nacos/CAT/公网；
- 已将 native 代码拆为 `access_server_config`、`access_server_observability`、
  `access_server_execution`、`access_server_runtime`、`access_server_validation` 五个显式组件，
  并建立 `fiber_access_server_tests`；
- 已实现项目列表、`ProjectConf`、`HostStrategy`、`RouteItem`、Duration/DataSize 的
  Java 兼容解码；
- 已实现版本化 `AccessConfigLimits`：在解析前限制 payload，在 codec/编译期限制 route、Host、
  header、CIDR、address、script/template、静态响应和 snapshot 预算；超限候选失败保旧；
- 已实现 route build-time 校验、CIDR/address 编译、RESPONSE body 预解码和
  service/cluster 上游计划；
- 已实现 Java 兼容 Host 校验与 exact/wildcard 匹配，并直接复用本仓库
  `RoutePathMatcher` 完成 Path/条件路由选择；
- 已实现跨项目全局 Host 树、候选构建失败保旧、同 version 忽略、Host 为空卸载，
  以及请求对旧不可变快照的 pin；
- 已实现 RESPONSE 的 TEXT/BASE64/TEMPLATE/空 body、静态 TEXT/BASE64 的协商式 gzip，以及
  PROXY/SCRIPT/TEMPLATE 通过共享 Fiber response writer 的请求级流式 gzip、
  受保护响应头过滤、header/body
  原子准备和统一 JSON/HTML 错误结果；项目匹配后的 access-owned header、最终 route/proxy
  header 和 trace header 由请求级 `AccessRequestTelemetry` 统一持有；
- 已实现可直接交给本地 HTTP server 的请求 handler，完成快照 pin、Host/Path/条件
  路由、X-Entry、HTTPS redirect、CIDR、request body limit 和 RESPONSE 串联；
- 已将 PROXY 接入同一 live handler；handler 将 pinned route 和轻量请求上下文直接交给
  executor，由 executor 完成 service/cluster/addresses、method、URI/rewrite/query、Java
  固定 header 过滤、proxy/context/source header、body framing/limit、timeout、flush 和
  WebSocket 请求条件；
- 已实现基于 `StealableHttp1ConnectionPoolSet`/`ClientHttp1Exchange` 的完整 `ProxyExecutor`
  状态机：先选择静态地址或 service endpoint，再构造实际 `Http1RequestHead`，随后查询
  connection pool，并在 miss 后完成 DNS/多地址连接；header/body 流式收发、动态 body
  limit、Java request timeout 和 request header 发送前的连接失败重选均已实现；pool
  lease、discovery generation 与栈上的 upstream exchange 保持到 response/tunnel 结束；
- 已实现普通 upstream response bridge：status/reason/header/body、Java 固定
  hop-by-hop 过滤、自定义响应头模板、Content-Length 特殊恢复、Location/Refresh
  回写、flush 和已知/动态 response body limit；
- 已实现 response header/body 等待期间的 downstream close 竞速、upstream 提前结束
  处理，以及 WebSocket 101 的双向 raw tunnel；101 不经过普通 HTTP body 完成路径；
- 真实 loopback upstream 已覆盖 chunked/Content-Length wire 请求、默认 Host/source
  header、body 字节、service 重选、同一 TCP 连接复用、响应头改写/覆盖、双方提前关闭
  和 WebSocket 双向字节；
- condition 和 `${...}` expression 已在候选快照发布前交给本地 C++ 脚本引擎预编译，
  请求只同步执行不可变程序；支持 `$path/$query/$header/$cookie/$req/$context`，
  编译失败保留上一版配置，通用 Java 脚本兼容不属于本次迁移范围；
- Java golden fixtures 已覆盖未知字段、重复字段、null、标量转型和主要配置字段；
- 已实现 owner-loop Nacos 配置图：项目列表驱动逐项目订阅增删；首次项目列表/route
  缺失、为空或非法时 fail closed，首次完整原子快照成功后，空/同 version/非法热更新
  保留当前路由，列表移除卸载项目，shutdown 等待全部 listener 关闭；
- 已实现独立 TLS 证书快照 watcher：从 leaf DNS SAN 编译 exact/单层 wildcard 索引，
  完整校验候选后原子切换，非法或空候选保留旧快照；ClientHello 热路径不分配、不加锁；
- 已实现 production gray 配置 codec、失败保旧的原子规则快照，以及 CIDR/ratio 对
  NamingService cluster 的覆盖；`context.cluster` 同样会覆盖 route 默认 cluster；
- 已实现 NamingService route 依赖协调、健康/权重/zone/cluster 过滤、不可变服务目录、
  per-worker SWRR、跨 worker 共享的 endpoint circuit、discovery generation pin，以及基于本地
  `DnsResolver` 的执行器 DNS adapter；
- 已建立兼容边界、详细配置/请求契约和分阶段验收清单；
- 已实现 `AccessServerRuntime`：启动 Nacos client/config/naming，建立 project/gray
  watcher 和 NamingService selector，在每个 HTTP worker 初始化 DNS resolver 与本地
  connection pool；首次 route/TLS 快照完整有效后绑定 listener，以实际端口注册 Nacos，
  等待实例状态成为 `Registered` 后才启动 serve；
- `AccessServer` 已收敛为 data-plane façade：`AccessWorkerResources` 独占 request handler、
  DNS、connection pool、worker metrics 和 CAT detach 生命周期，`AccessMetricsEndpoint`
  独占 metrics/activation listener；façade 只编排 initialize、bind、serve 和异步 shutdown；
- `main` 已装配 SIGINT/SIGTERM、accept loop、HTTP worker group、CAT sender loop、
  Nacos owner loop 和逆序关闭；关闭时先撤销实例注册，再关闭 metrics/业务 listener 与
  active exchange、指标采集和 CAT worker 上下文、connection pool/DNS、CAT client、配置和
  服务订阅、NamingService、ConfigService、NacosClient；
- 已通过真实 rnacos 验证既有启动、项目/路由首值、version 热更新和 SIGTERM 退出，并通过
  loopback listener 测试验证 HTTP worker 资源关闭；新增的 `Registered` 启动门禁已有确定性
  NamingService fake 覆盖，尚需重新执行真实 rnacos 互操作门禁，不能据此声称生产激活；
- 已实现 Java 测试环境 Host cluster 入口规则：`api_gray.example.com` 以
  `api.example.com` 路由，`gray` 作为请求 cluster，并向上游传递
  `ploto-origin-host`；无 Host cluster 时读取 `HI-TRACE-CLUSTER`；
- 已接入本地 CAT request tree：继续入站 `HI-TRACE-ID`/`HI-SPAN-ID-PARENT`/
  `HI-SPAN-ID`，响应写回 `Hi-Trace-Id`，代理调用生成下一 span；根事务采用 Java
  `URL` 类型和 `<project><route-pattern>` 名称，并记录 project、route、cluster、
  upstream、稳定错误名和最终响应状态；
- 已实现 Java `traceparent`/`tracestate` 传播：缺少 `traceparent` 时生成 sampled W3C
  header；解析 `tracestate` 的 `bnrc` GMP Base62 context 并绑定 `$context`，route
  context 更新后在 upstream 发送前保留其他 vendor member 并重建 `bnrc`；CAT 不可用时
  仍由请求级 telemetry 保持上述传播状态；
- 已接入独立 Prometheus listener，默认 `0.0.0.0:8001`；请求完成计数、inflight、
  duration，以及配置结果/readiness/全局 route snapshot 规模和 age 均使用固定 schema；
  动态 project/route/cluster/Host/Data ID 不作为指标 label，避免配置和请求输入形成无限时序；
- 已在同一运维 listener 上提供默认关闭、Bearer 鉴权的 `/v1/activation-evidence`：按实例报告
  route/project-list/gray/TLS 候选与 active 摘要、不可变快照 generation/fingerprint 和有界
  discovery 聚合；Project 明细使用绑定 evidence revision 的分页游标，配置内容和自由文本错误不出站；
- 访问日志已替换为 Java `ploto-gateway` `AccessLog` 逐字节兼容格式（每个 proxy attempt
  一行，详见「配置参考」一节），由独立写线程异步落盘；队列满时丢弃新日志，
  不反向影响请求执行；
- 2026-07-31 测试环境有限脚本语法快照已完成 352/352 配置 decode + compile-only；完整
  生产 corpus、阶段 8 请求/生命周期/稳定性差分和切流演练尚未完成，当前二进制可用于
  继续联调，但不满足生产切流条件。

首个迁移基线为 `ploto-gateway` commit
`22c2bf543b96b52c0ccecd4ceb07d4911c502f45`。后续若 Java 基线发生变化，应先更新
迁移文档中的基线、fixtures 和差异记录，再移植对应行为。

## 构建

```bash
git submodule update --init --recursive
cmake -S native -B native/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DFIBER_BUILD_TESTS=ON
cmake --build native/build --target fiber_app_access_server --parallel
cmake --build native/build --target fiber_app_access_gateway_validator --parallel
cmake --build native/build --target fiber_access_server_tests --parallel
ctest --test-dir native/build --output-on-failure -L access-server
```

聚焦 sanitizer 和显式 Docker/rnacos 互操作故障注入使用独立构建树：

```bash
npm run test:native:sanitizers
npm run test:native:interop
```

默认关闭的十组性能基准通过统一 Release+LTO runner 运行；结果写入被忽略的
`native/build-benchmarks/results/`：

```bash
ACCESS_SERVER_BENCHMARK_CPUSET=0-3 \
ACCESS_SERVER_BENCHMARK_MAX_WORKERS=4 \
npm run benchmark:native
```

覆盖、指标口径、quick 模式和 2026-08-18 基线见
[`docs/benchmark-baselines.md`](docs/benchmark-baselines.md)。

互操作 runner 只使用本机已有的 digest 固定镜像，不会隐式拉取；Docker 或镜像缺失时会 skip，
不能计作门禁通过。测试范围、重复次数和当前证据见
[`docs/sanitizer-and-interop.md`](docs/sanitizer-and-interop.md)。

生产差分/阶段 8 私有证据由 `npm run verify:native:cutover` fail closed 校验；仓库当前没有完整
production record，实际 gate 仍为 `NOT_MET`。所需环境变量、15 项 gate、artifact 格式和安全
边界见 [`docs/cutover-evidence-gate.md`](docs/cutover-evidence-gate.md)。

产物位于：

```text
native/build/apps/access-server
native/build/apps/access-gateway-validator
```

离线 validator 可在不生成 Nacos、CAT、Prometheus 和 access-server runtime target 的独立
构建树中构建：

```bash
cmake -S native -B native/build-validator-only -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DFIBER_BUILD_TESTS=OFF \
  -DACCESS_SERVER_BUILD_RUNTIME=OFF
cmake --build native/build-validator-only \
  --target fiber_app_access_gateway_validator --parallel
```

组件链接方向、源码归属和 validator 独立性门禁见
[`docs/build-boundaries.md`](docs/build-boundaries.md)。

### 离线 Validator

`access-gateway-validator` 读取一条 contract version 1 JSON 请求，payload 使用 basic
Base64，单次协议输入上限为 8 MiB：

```json
{
  "contractVersion": 1,
  "requestId": "request-id",
  "kind": "project_route",
  "project": "example",
  "payloadBase64": "..."
}
```

`kind` 支持 `project_route` 和 `gray_rules`。项目配置会执行完整 codec、Host/Path/CIDR、
模板和 condition 脚本编译；gray 校验额外阻止未知 entry、重复 entry、越界 ratio 和非法
CIDR。结果始终是单条 JSON，包含 `contractVersion`、`valid`、`normalized` 和脱敏的
`errors`，不会回显 payload。

`access-gateway-validator --describe-config-limits` 输出 runtime 与 Validator 共用的 strict
schema version 1 限额 JSON。Console 在启动时探测该输出；完整数值和失败语义见
[`docs/config-resource-limits.md`](docs/config-resource-limits.md)。

## 运行

复制示例配置，至少修改 Nacos 地址，并把 `ACCESS_SERVER_NETWORK_ENTRY` 设为该实例服务的入口网络
（缺失时启动失败）：

```bash
cp native/access-server/access-server.env.example access-server.env
./native/build/apps/access-server access-server.env
```

不传参数时默认读取当前目录的 `access-server.env`。`--help` 只打印命令行用法。

进程默认值与安全监听器约束是：

- TLS 监听 `0.0.0.0:8443/tcp`，ALPN 提供 HTTP/2 与 HTTP/1.1；仅当
  `ACCESS_SERVER_TLS_ENABLED=true` 时绑定；
- HTTP/3 在 TLS 监听相同地址和端口监听 UDP，并通过 `Alt-Svc` 发布；
- 明文 HTTP/1.1 监听 `0.0.0.0:8000/tcp`，与 TLS 监听并行；禁用 TLS 时这是唯一流量监听；
- Prometheus `/metrics` 监听 `0.0.0.0:8001`；同一 listener 上的实例证据接口默认关闭，启用时
  必须同时配置稳定实例 ID 和独立 Bearer token；
- HTTP worker 数在启动时根据进程 CPU affinity 和 cgroup v1/v2 CPU quota 自动确定；
- 默认 request body 上限 400 MiB；
- upstream HTTPS 默认保持 Java `legacy_insecure` 兼容模式；可显式切换系统 CA 或挂载的
  自定义 CA bundle 校验；
- upstream hostname DNS 默认在 EventLoop 启动前严格读取 `/etc/resolv.conf`，将最多三个
  nameserver 及 timeout/attempts/rotate 完整注入每个 HTTP worker；不会隐式回退公共 DNS；
- 多地址 upstream 默认使用单一 3 秒 deadline 的 Happy Eyeballs 连接，250 ms 后交错启动另一
  地址族，最多并发 2 个 TCP attempt；一次逻辑连接只持有一个 pool lease；
- 客户端地址默认取 socket peer，忽略所有 forwarding header；access log 的 clientIp 列
  例外，按 Java 语义直接取 `X-Real-IP`，缺失时回退 transport peer；
- access log 输出 Java 兼容制表符分隔行，receivedPath 不含 query，不转义、不截断、不采样；
- 项目列表 `ploto.unified-access.projects`，route 前缀
  `ploto.unified-access.route.`，group `ACCESS-SERVER`；
- gray data ID `ploto.unified-access.gray-match`；
- Naming/gray group `DEFAULT_GROUP`；service 路由缺省 cluster 固定为 `default`。
- 测试环境 Host cluster 模式默认关闭；仅在明确配置
  `ACCESS_SERVER_TEST_MODE=true` 时启用。同一开关控制测试环境的 cluster 回退白名单
  `ploto.test.temp-cluster-apps`（DEFAULT_GROUP，service→cluster 集合）：请求指定 cluster
  选择失败（无实例）且未列入白名单时回退用配置 cluster 重选；production 对无实例与
  熔断失败均无条件回退（与 Java decider 一致）。

完整键和值示例见 [`access-server.env.example`](access-server.env.example)。配置文件采用
严格的 `KEY=VALUE` 行格式，空行和以 `#` 开头的注释会忽略；重复键和未知键会使进程
启动失败。TLS 与 HTTP/3 默认开启，进程从
`ploto.unified-access.tls-certificates` / `ACCESS-SERVER` 等待首个完整证书快照；缺失、过期、
私钥不匹配或 TCP/UDP 绑定失败时 fail closed。文件证书配置已移除。兼容明文 HTTP 时必须同时
显式关闭 TLS 与 HTTP/3。
`ACCESS_SERVER_DNS_MODE=system`（默认）会从 `ACCESS_SERVER_DNS_RESOLV_CONF` 指定的文件加载
Fiber 有界 resolver 配置；文件缺失、无 nameserver、地址非法或超过三个 nameserver 时启动前
fail closed。`search`/`ndots` 等尚未执行的设置会显式进入固定维度指标，不会被当作已经支持。
`ACCESS_SERVER_DNS_MODE=override` 则要求通过 `ACCESS_SERVER_DNS_SERVERS` 提供 1-3 个逗号分隔的
unicast IPv4/IPv6 literal，端口固定为 53。两种模式均不会添加 `8.8.8.8` 或其他隐式 fallback。
解析结果在进程生命周期内不可变；修改系统 resolver 文件需要滚动重启。

`ACCESS_SERVER_UPSTREAM_CONNECT_TIMEOUT_MILLIS` 是一次 selected-upstream 连接的共享总期限，范围
为 10-60000 ms。上游 endpoint 熔断（同时作用于 NamingService `service` 路由与静态 `addresses`
路由）默认关闭；通过 `ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_ENABLED=true` 启用，启用后可按需
调整 `ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_MAX_FAILS`（1-100000，默认 25）和
`ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_FAIL_TIMEOUT_MILLIS`（100-3600000 ms，默认 30000 ms），
关闭状态下配置这两项参数会在启动阶段报错（与原 Java 默认开启 25 次/30s 熔断相比，此处默认显式
关闭，需要熔断保护时请按需开启）。`ACCESS_SERVER_HAPPY_EYEBALLS_ENABLED=true`（默认）在 DNS 返回多个地址时调用
Fiber 固定容量 connector；`ACCESS_SERVER_HAPPY_EYEBALLS_DELAY_MILLIS` 范围为 10-2000 ms 且不得
超过总期限，`MAX_CONCURRENT_ATTEMPTS` 范围为 1-4，`FIRST_ADDRESS_FAMILY_COUNT` 范围为 1-16，
地址族策略只能为 `v6_first` 或 `v4_first`。所有 TCP attempt 共用上述期限；首个成功者继续 TLS，
其余 attempt 被取消并关闭。连接池只为整次竞速取得一个 lease，外层 service selection 仍最多执行
Java 兼容的三次 endpoint 尝试。显式关闭 Happy Eyeballs 时保留逐地址串行兼容路径。

`NACOS_SERVER_ADDRESSES` 当前仍要求逗号分隔的 IP literal。Nacos 因而不借用 HTTP worker 的
loop-affine resolver；若未来开放 hostname，必须在 Nacos owner loop 建立并按 service/client 之前
关闭独立 resolver 生命周期。
CAT 默认关闭；任一 `CAT_*` 设置非空后必须给出完整 app key、hostname、IP，以及
至少一个 router 或 bootstrap collector。CAT 不可用会在启动阶段 fail closed，不会
静默退化为无 trace 的生产实例。

`ACCESS_SERVER_UPSTREAM_TLS_MODE` 控制出站 HTTPS 的进程级信任策略：

- `legacy_insecure`（默认）保持 Java `InsecureTrustManagerFactory` 行为，不校验 upstream 证书；
- `system_ca` 使用 Fiber 探测到的系统 CA bundle；
- `custom_ca` 要求 `ACCESS_SERVER_UPSTREAM_TLS_CA_FILE` 指向已挂载的 PEM CA bundle。

安全模式会在 EventLoop 启动前初始化 trust store，路径不存在或 bundle 无效时启动失败，错误和日志
不回显路径。hostname endpoint 自动发送同名 SNI 并校验证书名；IP endpoint 不发送 IP-valued SNI，
而是校验证书的 IP identity。该策略在进程生命周期内固定。CA bundle 内容变更不作为热更新；需要
滚动重启以重新验证文件并排空按旧 trust store 建立的连接。

PROXY Route 可用 `upstream_tls` profile 覆盖进程默认策略，单独配置校验模式、CA、SNI、校验名和
mTLS 客户端身份。每个 profile 使用独立的连接池 affinity，不会与其他 profile 复用连接。字段规则和
证书轮换顺序见[路由规则与详细用法](../../docs/user-guide/zh-CN/routing.md)。

`ACCESS_SERVER_CLIENT_METADATA_MODE` 控制请求来源信任边界：

- `direct`（默认）：client IP 取入口层合成的 `X-Real-Ip`（`apply_network_entry_headers` 在请求
  处理前用部署声明的 `ACCESS_SERVER_NETWORK_ENTRY` 覆盖客户端提交的值）：通常即 socket peer，
  `internet` 入口取 CDN 的 `EO-Connecting-IP`。合成值缺失或不可解析时回落 socket peer，CIDR 不
  跳过。scheme 取业务 listener 的真实 TLS 状态；`Forwarded`、`X-Forwarded-For`、
  `X-Forwarded-Proto` 转发链仍被忽略；
- `trusted_proxy`：仅当 socket peer 命中 `ACCESS_SERVER_TRUSTED_PROXY_CIDRS` 时解析转发头。
  地址优先级为 `Forwarded`、`X-Forwarded-For`、`X-Real-Ip`，并从右向左剥离可信代理 hop；
- `legacy_headers`：只用于明确的 Java 兼容迁移，保留旧的 header 全信任、非法/缺失
  `X-Real-Ip` 跳过 CIDR 语义，不适用于可被非受信网络访问的 listener。

`ACCESS_SERVER_NETWORK_ENTRY` 必填：声明实例服务的入口网络（如 `internet`、`vdi`、`desktop`），
缺失时进程拒绝启动。入口头合成分配失败时请求 fail-closed（断开连接），绝不带着可伪造的客户端
值继续。未显式配置 `ACCESS_SERVER_CLUSTER` 时，实例向 Nacos 注册的 cluster 默认取
`ACCESS_SERVER_NETWORK_ENTRY`；若同时配置了 `ACCESS_SERVER_ZONE`，则自动拼接为
`<zone>-<cluster>`（例如 `sh-internet`）。显式设置 `ACCESS_SERVER_CLUSTER` 时优先使用显式值，
同样受 `[A-Za-z0-9_-]` 与 255 字节上限约束。

`trusted_proxy` 必须提供至少一个严格 IPv4/IPv6 CIDR；其他模式配置该列表会启动失败。非法、重复
参数、空 hop、超过 32 hop 或 XFF/XFP 数量错位不会降级读取较低优先级 header，而是回退 socket
peer 和 listener scheme。路由 CIDR、gray、HTTPS redirect、Location/Refresh、CAT 与 access log
共享同一次解析结果。

Access log 输出 Java `ploto-gateway` `AccessLog` 的逐字节兼容格式：每个 proxy attempt 一行，
制表符分隔的 20 列（时间戳、`[INFO ploto.ACCESS_LOG] - -`、网关名、traceId、hiTraceId、
traceparent、method、host、clientIp、receivedPath、serverIp、appName、三个 cluster、
backendIp、forwardUri、httpCode、connectNano、responseMillis）。时间戳取 attempt 开始时刻，
connectNano 为新建连接的建连耗时（微秒 ×1000）或复用连接的负已服务请求数，responseMillis
在响应头到达时定格；body 或隧道阶段之后的失败不回改已提交的行。receivedPath 不含 query，
内容不做转义、截断或采样；路由解析失败等未产生可用 upstream plan 的请求不输出行，
Response 直出路由同样不输出（与 Java ServiceExchange 一致）。traceId 取入站 `X-B3-TraceId`，
缺失时生成 16 位小写 hex；hiTraceId 取入站 `HI-SPAN-ID`，缺失时取根事务的 message id，CAT
未启用时为 `-`。网关名固定为 `access-server-` 拼接 `ACCESS_SERVER_NETWORK_ENTRY` 的值。

日志经 Fiber 共享日志管线（LogWorker）异步落盘，无独立写线程：`ACCESS_SERVER_ACCESS_LOG_DIR`
（默认 `/data/logs/ploto-server`）必须存在且可写，目录留空则完全关闭 access log；启动时打开
失败仅禁用 access log 并提示 stderr，不影响请求，运行期写失败丢弃该行并计数。
`access.log` 超过 100 MB 轮转为 `access.log.<UTC时间戳>.<序号>.log` 归档，按数量保留 300 个
（无时间保留）。access 行与诊断日志共用一条 DropNewest 队列（64 MiB 字节预算），满时丢弃
新到的行并计数，绝不阻塞请求 worker。

#### JSON 访问日志（可选）

`ACCESS_SERVER_JSON_ACCESS_LOG_ENABLED=true` 时，同一目录下另写 `access-json.log`：按 nginx
`log_format` 的 46 个键名和顺序，**每个请求一行** JSON，末尾再加 `hi_trace_id`、`trace_parent`
两个键（取值同 Java access log 的 hiTraceId、traceparent 两列）。所有值都是字符串，没有数据
的写 `""`；输出保证是合法 JSON。Java access log 不受影响，非代理路由（RESPONSE、SCRIPT）和
错误响应也各有一行。默认关闭，依赖 `ACCESS_SERVER_ACCESS_LOG_DIR`，轮转参数与 `access.log`
相同。

注意：`http_cookie`、`http_authorization` 按请求头**原文**记录，会话和凭据会明文落盘；开启前
确认日志目录和采集链路按凭据级别保护。`request_length` 的请求头部分是估算值；`send_client_size`
只含响应体，与 `send_client_body_size` 相同。完整的键表、与 nginx 的差异和限制见
[`docs/json-access-log.md`](docs/json-access-log.md)。

### 机房内形态：`idc-access-server`

CMake 目标 `fiber_app_idc_access_server`（产物 `native/build/apps/idc-access-server`）复用同一套 runtime、
日志和访问日志，只提供明文 HTTP/1.1 监听：`ACCESS_SERVER_TLS_ENABLED=true` 或关闭明文监听时启动直接失败。
Data ID 与 group 仍由 env 配置，典型部署是 IDC 通道（`ACCESS_SERVER_ROUTE_GROUP=IDC-HOST`）加每节点一份的项目列表。
不经 Console 部署时使用 [`deploy/idc-access-server/`](../../deploy/idc-access-server/README.md)
里的 env 模板、systemd unit 和 `publish.py`。

### 同步测试环境 Nacos 配置

`scripts/sync_test_nacos.py` 按 access-server 的实际订阅图导出项目列表、列表引用的
全部 route，以及 gray-match 配置，并可直接发布到测试 rnacos。工具在进程内禁用
HTTP/HTTPS 代理。源地址和凭据由环境变量或参数注入，不在仓库中提供默认值，且源地址、
token 和密码都不会写入 dump 或 manifest。输出目录必须为空，建议放在已忽略的
`temp/` 下：

```bash
ACCESS_SERVER_SOURCE_NACOS_URL='...' \
ACCESS_SERVER_SOURCE_NACOS_USERNAME='...' \
ACCESS_SERVER_SOURCE_NACOS_PASSWORD='...' \
python3 native/access-server/scripts/sync_test_nacos.py \
  --destination-url http://127.0.0.1:18848/nacos \
  --output-dir temp/access-server-nacos-dump
```

同步完成后工具会逐项回读 rnacos 并比较原始内容；`manifest.json` 记录 dataId、group、
字节数和 SHA-256，但不记录 token 或密码。另生成与导出时间无关的 canonical
`content-manifest.json`、`content-manifest.sha256`，并只在 stdout 输出安全的总
`corpus_sha256`。若项目列表引用了不存在的 route，该 dataId 保持 rnacos `NotFound` 状态，并记录
在 `missingRoutes` 中；这样的不完整 corpus 不能通过最终门禁。

首次项目列表和每个引用 route 必须存在、非空且通过完整编译/跨项目校验，TLS 开启时证书快照也
必须有效；确定性缺失或非法候选立即失败，尚未到达的订阅最多等待
`ACCESS_SERVER_INITIAL_CONFIG_TIMEOUT_MILLIS`。门禁成功后先绑定 listener，再向 Nacos 注册所选
业务 address:port；只有注册状态成为 `Registered` 才开始 accept/serve。运行期非法候选只记录
拒绝证据并保留 last-known-good 快照，不撤销注册或停止监听。

### 预热后交接监听

本机 TCP 预热升级由常驻的 `access-server-boss` 托管：boss 拉起新代，新代完成配置和应用
worker 准备后，boss 通知旧代释放监听，确认 `released`（或旧代已退出）后才让新代绑定并开始
接流量，新代随后后台注册 Nacos。普通冷启动（独立运行、boss 首次启动和崩溃恢复）仍保留注册
成功后才 serve 的门槛。业务/status 端口必须固定且一致。允许开启 HTTP/3：新老进程使用 UDP
`SO_REUSEPORT`，旧 UDP socket 沿用现有排空流程，不阻挡 TCP 交接。重叠期间 HTTP/3 请求可能
失败，包括新建连接；不保证 QUIC 连接连续性。

```bash
# boss 的控制 socket 目录属于服务用户，且不可被 group/other 写入。
access-server-boss --socket=/run/access-server/boss.sock \
  --server=/opt/access-server/bin/access-server --config=/etc/access-server/access-server.env
# 替换二进制（保留 <server>.prev）并升级；明确失败时 CLI 恢复 .prev。
access-serverctl upgrade --socket /run/access-server/boss.sock --binary /tmp/access-server-new
access-serverctl status --socket /run/access-server/boss.sock
```

不带 `--boss-fd` 的 `access-server <config.env>` 仍独立冷启动，但不提供进程内升级。boss
崩溃时子进程读到通道 EOF，有界排空 5 s 后退出；serving 代崩溃或释放后激活失败时，boss 用
最后一次进入 serving 的二进制 inode 冷启动恢复。两代可以共用同一个访问日志目录。

构建使用 `fiber_app_access_server_boss` 和 `fiber_app_access_serverctl` target，产物为
`native/build/apps/access-server-boss` 与 `native/build/apps/access-serverctl`。
完整状态、失败处理和集成验证入口见[预热升级文档](../../docs/access-server-prewarm-upgrade-design.md)。

## 目录

- `CMakeLists.txt`：应用目标和后续应用内静态库、测试的构建入口；
- `src/main.cpp`：进程配置、loop group、信号和有序关闭；
- `src/config/`：统一接入配置 wire model 和 Java 兼容 codec；
- `src/routing/`：compiled model、CIDR、Host/Path matcher 和全局不可变快照；
- `src/execution/`：live request handler、无状态 Host/Route policy evaluator、RESPONSE
  计划/执行、一次性 PROXY request plan、连接重试与 connected upstream attempt 边界、模板
  适配边界和统一错误响应；
- `src/observability/`：请求 CAT 上下文、固定 schema Prometheus 指标和 logging
  category；
- `src/runtime/`：本地脚本 runtime、候选快照编译/原子发布、Nacos 配置 watcher、
  production gray、NamingService selector、per-worker DNS/pool、HTTP server 和进程
  runtime；
- `src/validation/`：离线 Native Validator 的有界版本协议与权威校验编排；
- `scripts/`：测试环境 Nacos 配置图的无代理导出、rnacos 发布和回读校验工具；
- `tests/`：access-server 聚焦测试和 Java golden fixtures；
- `docs/migration-plan.md`：范围边界、C++ 模块划分、工作包和阶段门槛；
- `docs/compatibility-contract.md`：配置字段、热更新和 HTTP 请求执行的 Java 契约；
- `docs/json-access-log.md`：可选 JSON 访问日志的开关、键与取值、和 nginx 的差异；
- `docs/config-resource-limits.md`：Project List、route、gray 的版本化资源上限和失败保旧语义；
- `docs/config-compilation.md`：route/TLS 在 nacos owner loop 的内联编译、每通知终态语义、
  owner-loop 发布和有序关闭契约；
- `docs/config-publication-typestate.md`：Project 候选从 Prepared 到 Ready 再到 commit 的
  move-only 类型状态、取消和兼容语义；
- `docs/bounded-metrics.md`：请求、配置、Nacos/发现、TLS、proxy/DNS/pool/WebSocket、异步日志
  与 CAT 指标的固定 label 集、readiness/snapshot 语义、并发成本及仍待实现的 O-02 范围；
- `../../docs/activation-evidence.md`：实例证据协议、鉴权和分页边界、collector 租约/TTL、
  Release 聚合状态和部署检查；
- `docs/script-corpus-differential.md`：测试环境有限 condition/template/rewrite 快照的证据
  元数据、完成层级、未完成的生产/阶段 8 门禁和私有 corpus 复跑方式；
- `docs/cutover-evidence-gate.md`：production corpus、同请求差分、阶段 8、激活、灰度和回滚的
  版本化私有 evidence schema、digest 验证与 fail-closed 状态；
- `docs/sanitizer-and-interop.md`：ASAN/UBSAN、TSAN 和固定 rnacos 外部故障注入的设计、命令与证据；
- `docs/benchmark-baselines.md`：十组默认关闭 benchmark 的统一 runner、覆盖矩阵、证据格式和基线；
- `docs/optimization-analysis.md`：代码职责、生命周期、性能、安全和可观测性优化分析，
  以及 Access Gateway 与 Fiber 上游的改造归属。
- `docs/code-architecture-api-review.md`：当前代码结构、class 职责、API 参数/返回值、构建契约和
  后续重构优先级复核。

业务代码开始迁移后，按职责放入 `src/config/`、`src/routing/`、`src/execution/`、
`src/runtime/` 和 `src/observability/`；对应测试放入 `tests/`，并在本目录的
`CMakeLists.txt` 中注册。

## 迁移原则

- Java 配置字段、默认值、宽松输入、Nacos data ID/group、路由优先级和错误结果
  属于外部兼容契约，未经明确决定不改名、不折叠；
- 配置更新先完整解析和校验，再以不可变快照发布；请求不能混用新旧配置；
- 热路径遵循本仓库的内存与异步约束，不按 Java 对象模型逐类机械翻译；
- 不把通用脚本语法、connection pool 算法或监控客户端内部行为纳入迁移验收；
- 每一阶段先增加聚焦测试，再接入下一层运行时依赖；
- 缺失或无效的控制面数据不得产生可用路由；切流前仍需完成阶段 7/8 的观测和差分门槛。

详细范围与阶段见 [`docs/migration-plan.md`](docs/migration-plan.md)，字段和请求契约见
[`docs/compatibility-contract.md`](docs/compatibility-contract.md)。
