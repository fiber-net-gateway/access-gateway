# JSON 访问日志

`access-server` 可以在 Java 兼容 access log 之外，按 nginx `log_format` 的键名和顺序输出一种
JSON 访问日志：**每个请求一行**，落在同一个日志目录的 `access-json.log`。两种日志相互独立，
JSON 日志不影响 Java 日志的内容和行数。

## 开关

```ini
ACCESS_SERVER_ACCESS_LOG_DIR=/data/logs/ploto-server
ACCESS_SERVER_JSON_ACCESS_LOG_ENABLED=true
```

- 默认关闭。`ACCESS_SERVER_JSON_ACCESS_LOG_ENABLED` 只接受 `true` / `false`，其他值启动失败。
- JSON 日志依赖 `ACCESS_SERVER_ACCESS_LOG_DIR`：目录为空或不可写时两种日志都不输出；
  只有 `access-json.log` 打不开时，仅跳过 JSON 日志并在 stderr 提示，进程照常启动。
- 日志配置在进程启动时确定，改开关或目录需要重启。
- `access-json.log` 的落盘方式与 `access.log` 相同：经 Fiber 共享日志队列异步写入，1 秒 flush，
  超过 100 MB 轮转为 `access-json.log.<UTC时间戳>.<序号>.log`，按数量保留 300 个；队列满时
  丢弃新到的行，不阻塞请求。JSON 行比 Java 行长（参考值约 1.1 KB，带 Cookie 时更长），
  同样的轮转参数下保留的时间更短。

## 键与取值

前 46 个键与 nginx `log_format ngx_json` 一一对应，顺序相同；最后两个键是 trace 标识。
所有值都是 JSON 字符串，没有数据的写 `""`（同 nginx `escape=json`）。

| 键 | nginx 变量 | 取值 |
| --- | --- | --- |
| `@timestamp` | `$time_iso8601` | 出行时刻，本地时区，秒级，如 `2025-10-09T16:53:20+08:00` |
| `server_addr` / `server_port` | `$server_addr` / `$server_port` | 接受这个连接的监听地址和端口 |
| `server_name` | `$server_name` | 处理这个请求的项目名；没有项目匹配时为空 |
| `server_protocol` | `$server_protocol` | `HTTP/1.1`、`HTTP/1.0`、`HTTP/2.0`、`HTTP/3.0` |
| `client_ip` | `$remote_addr` | TCP 对端地址（CDN 或负载均衡后面是它们的地址） |
| `client_user` | `$remote_user` | `Authorization: Basic` 凭据里的用户名 |
| `status` | `$status` | 发给客户端的状态码；响应头没发出去时为 `0` |
| `request_method` | `$request_method` | 方法 |
| `request_length` | `$request_length` | 请求行、请求头、请求体的字节数（估算，见下） |
| `request_time` | `$request_time` | 请求耗时，秒，三位小数 |
| `request_url` | `$request_uri` | 客户端发来的原始 URI，含 query |
| `request_line` | `$request` | 方法、原始 URI、版本拼成的请求行 |
| `send_client_size` | `$bytes_sent` | 响应体字节数，与 `send_client_body_size` 相同；响应头不统计（nginx 的 `$bytes_sent` 含响应头） |
| `send_client_body_size` | `$body_bytes_sent` | 发给客户端的响应体字节数 |
| `proxy_protocol_addr` | `$proxy_protocol_addr` | 恒为空：网关不接受 PROXY protocol |
| `proxy_add_x_forward` | `$proxy_add_x_forwarded_for` | 客户端的 `X-Forwarded-For` 加对端地址，用 `, ` 连接；声明了 `ACCESS_SERVER_NETWORK_ENTRY` 时，就是入口头合成后转给 upstream 的值 |
| `proxy_port` / `proxy_host` | `$proxy_port` / `$proxy_host` | 最后一个选中的 upstream 的端口和 authority；非代理路由为空 |
| `upstream_host` | `$upstream_addr` | 每次上游尝试拨的 `ip:port`，重试时用 `, ` 连接（最多 4 次） |
| `upstream_status` | `$upstream_status` | 每次上游尝试的状态码；没拿到上游响应头的失败记 502，超时 504，客户端中止 499，选不到地址 502 |
| `upstream_cache_status` | `$upstream_cache_status` | 恒为空：没有 upstream 缓存 |
| `upstream_response_time` | `$upstream_response_time` | 每次上游尝试从开始到结束的耗时，秒，三位小数 |
| `upstream_header_time` | `$upstream_header_time` | 每次上游尝试从开始到收到上游响应头的耗时 |
| `upstream_cookie_name` | `$upstream_cookie_name` | 最后一个应答的 upstream 响应头里全部 `Set-Cookie`，用 `, ` 连接 |
| `upstream_response_length` | `$upstream_response_length` | 每次上游尝试从 upstream 读到的响应体字节数 |
| `http_host` | `$host` | 请求的 `Host` 头，转小写、去掉端口 |
| `http_cookie` | `$http_cookie` | 请求的 `Cookie` 头，原文 |
| `http_user_agent` / `http_origin` / `http_upgrade` / `http_referer` | `$http_*` | 对应的请求头，原文 |
| `http_x_forward` | `$http_x_forwarded_for` | **客户端发来的** `X-Forwarded-For` |
| `http_x_forwarded_proto` | `$http_x_forwarded_proto` | **客户端发来的** `X-Forwarded-Proto` |
| `https` | `$https` | TLS 连接为 `on`，否则为空 |
| `http_scheme` | `$scheme` | `http` 或 `https` |
| `gzip_ratio` | `$gzip_ratio` | 原始大小除以压缩后大小，两位小数（71 字节压成 34 字节记 `2.09`）；未压缩为空 |
| `realpath_root` / `document_root` | 同名 | 恒为空：网关不提供静态文件 |
| `is_args` / `args` | `$is_args` / `$args` | 有 query 时为 `?`，否则为空；query 原文 |
| `connection_requests` | `$connection_requests` | 这条连接上的第几个请求 |
| `connection_number` | `$connection` | 连接的进程内序号 |
| `ssl_protocol` / `ssl_cipher` | `$ssl_protocol` / `$ssl_cipher` | TLS 版本和套件，如 `TLSv1.3`、`TLS_AES_128_GCM_SHA256`；明文连接为空 |
| `http_authorization` | `$http_authorization` | 请求的 `Authorization` 头，原文 |
| `hi_trace_id` | — | 入站 `HI-SPAN-ID`；没有时取根事务的 message id，CAT 未启用则为空。与 Java access log 的 hiTraceId 列相同 |
| `trace_parent` | — | 网关为这个请求使用的 W3C `traceparent`（入站的，或自己生成的）。与 Java access log 的 traceparent 列相同 |

请求头的值在请求进入 handler 时取快照：入口头合成（`X-Forwarded-For`、`X-Forwarded-Proto`）
和边缘函数之后的改写不会反映到日志里，`http_x_forward`、`http_x_forwarded_proto` 始终是
**客户端自己发的值**。

输出一定是合法 JSON：`"`、`\`、控制字符会被转义，不是合法 UTF-8 的字节按
`\u00XX` 写出（`\xFF` 写成 `\u00FF`），不丢字节。

## 和 nginx 不一样的地方

- **一行一个请求。** Java 格式是每次上游尝试一行；JSON 格式是每个请求一行，在请求结束时
  写出，重试体现在 `upstream_*` 的逗号列表里。非代理路由（RESPONSE、SCRIPT）的 `upstream_*`、
  `proxy_*` 为空。
- **`send_client_size` 只含响应体。** 响应头不统计，所以它和 `send_client_body_size` 相同；nginx 的
  `$bytes_sent` 是含响应头的。`send_client_body_size` 也只算响应体本身，不含 chunked 分块开销；
  nginx 的值含。
- **`request_length` 的请求头部分是估算的。** Fiber 不记录请求头的线上字节数：请求体字节数是
  准确的，但只统计**网关读过**的请求体——请求体没被读完就回了响应（比如直接拒绝的大上传）时，
  没读的部分不计。请求行和请求头按 `Name: value` 的文本长度累加；HTTP/2、HTTP/3 上没有文本
  请求头，这个数是等价的 HTTP/1.1 文本长度。
- **`request_time` 从进入 handler 开始算**，nginx 从读到请求的第一个字节开始算，差一个请求头
  的接收时间。
- **进不了 handler 的请求没有行。** 请求行或请求头解析失败、请求头过大时，Fiber 直接断开
  连接，不产生 JSON 行；nginx 会为这类请求记一条 400 或 431。
- **`server_name` 是项目名。** nginx 里是 `server` 块 `server_name` 的第一个名字。
- **`upstream_cookie_name` 记整条 `Set-Cookie`。** nginx 的 `$upstream_cookie_name` 是 upstream
  响应里名为 `name` 的那一个 cookie。
- **`client_ip` 是 TCP 对端。** 网关在 CDN 或负载均衡后面时，这里是 CDN 节点的地址，不是真实
  客户端地址；真实客户端地址在 `X-Real-Ip`（入口头合成后的值）里，这个格式没有对应的键。

## 敏感信息

`http_cookie` 和 `http_authorization` 记录请求头**原文**：会话 Cookie、Bearer token、Basic
凭据（Base64 解开就是账号密码）都会落到日志文件里。能读到 `access-json.log` 的人就能拿到
这些凭据。开启前确认日志目录的权限和日志采集、留存的链路都按凭据的级别保护；采集端不需要
这两个字段时，建议在采集器里丢弃它们。

这是对 [AGENTS.md](../../../AGENTS.md) 安全约定（authorization 头、cookie 不得写入日志）的
一项明确例外，默认关闭，由每个实例的环境文件显式开启。
