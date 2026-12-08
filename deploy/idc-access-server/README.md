# idc-access-server 部署包（直接发布到 Nacos）

`idc-access-server` 是机房内的明文数据面入口（`native/access-server/src/idc_main.cpp`）：只起一个
HTTP/1.1 业务端口和一个 metrics 端口，TLS 开启时拒绝启动。本目录用于**不经任何控制面**部署它——节点配置以文件形式维护，
由 `publish.py` 直接发布到 Nacos，实例按 Nacos 通道订阅。它既不经过本仓库自带的 Console（`web/` + `server/`），
也不经过仓库之外的管理台。

需要 TLS、HTTP/2、HTTP/3 时用 `access-server`。审批、发布历史和按实例的激活证据不在本包范围内。
经本包发布的配置只存在于节点目录和 Nacos 里，管理台看不到它。

> **进 git 的只有模板和工具。** 真实节点目录里有内网域名、服务器地址、服务名和 Nacos 地址，属于敏感信息，
> 不要提交到仓库：放在仓库之外，或放在被忽略的目录（如 `temp/`）里。本目录的 `nodes/example/`
> 只用保留域名（`example.com`）和文档保留网段（`192.0.2.0/24`）做示例。

## 目录

```text
deploy/idc-access-server/
├── idc-access-server.env.example        进程 env 模板
├── systemd/idc-access-server.service    systemd unit（boss 监督）
├── publish.py                           发布脚本
├── test_publish.py                      发布脚本的单元测试
└── nodes/example/                       节点目录模板（真实节点目录不进 git）
    ├── node.json                        Nacos 通道与项目列表
    ├── routes/<project>.json            每个 project 一份路由
    └── idc-access-server.env.example    该节点的 env
```

```text
真实节点目录（不进 git）──publish.py──▶ Nacos ──订阅──▶ idc-access-server 实例
                         原生校验 · 对比 · 回读
```

实例与发布脚本必须指向同一个通道。`node.json` 的 `group`、`projectsDataId`、`routeDataIdPrefix` 等于 env 里的
`ACCESS_SERVER_ROUTE_GROUP`、`ACCESS_SERVER_PROJECTS_DATA_ID`、`ACCESS_SERVER_ROUTE_DATA_ID_PREFIX`；
`publish.py --env <env 文件>` 会检查这一点。

## 首次部署

### 1. 构建

按 access-server 现有部署规程的三个开关构建（`Unix Makefiles`、`FIBER_USE_LIBCXX=ON`、`FIBER_ENABLE_HTTP3=ON`），目标多一个
`fiber_app_idc_access_server`，产物名 `idc-access-server`：

```sh
cmake --build native/build --parallel 16 --target \
  fiber_app_idc_access_server fiber_app_access_server_boss fiber_app_access_serverctl
cmake --build native/build --target fiber_app_access_gateway_validator   # 发布脚本的机器需要
```

### 2. 安装（目标机，每台一次）

示例用服务用户 `access-gateway`；按目标机的实际用户修改 unit 的 `User` / `Group` 和下面的属主。

```sh
sudo mkdir -p /opt/access-gateway && sudo chown access-gateway:access-gateway /opt/access-gateway
# 上传 idc-access-server、access-server-boss、access-serverctl 到 /opt/access-gateway/ 后：
chmod 0755 /opt/access-gateway/idc-access-server /opt/access-gateway/access-server-boss /opt/access-gateway/access-serverctl
sudo mkdir -p /data/logs/idc-access-server && sudo chown access-gateway:access-gateway /data/logs/idc-access-server
# env 文件：在目标机上填好 Nacos 地址与凭据，权限 0600，不进 git
install -m 0600 idc-access-server.env /opt/access-gateway/idc-access-server.env
sudo install -m 0644 systemd/idc-access-server.service /etc/systemd/system/idc-access-server.service
sudo systemctl daemon-reload
```

boss 会拒绝启动属组或其他用户可写的 `idc-access-server` 二进制（日志报 `cannot open access-server binary
error=permission`），所以必须是 `0755`。

### 3. 发布配置

在能访问 Nacos、且有 `access-gateway-validator` 的机器上执行。`NODE` 指向真实节点目录（不进 git 的那一份）。凭据只走环境变量：

```sh
export NACOS_USERNAME=... NACOS_PASSWORD=...
NODE=<真实节点目录>
python3 deploy/idc-access-server/publish.py --node "$NODE" --env "$NODE/idc-access-server.env"   # 校验并给出计划，不写
python3 deploy/idc-access-server/publish.py --node "$NODE" --apply                               # 写入并回读
```

### 4. 启动与健康检查

```sh
sudo systemctl enable --now idc-access-server
/opt/access-gateway/access-serverctl status --socket /opt/access-gateway/idc-boss.sock
#    期望 "activeState":"serving" 且 "activeRegistration":"registered"；drainingPid 非 0 属正常
curl -sf http://127.0.0.1:8001/metrics | grep -E '^access_server_config_(readiness|projects)'
```

冷启动的门槛与 `access-server` 相同：拿到项目列表和每个路由的首值、并在 Nacos 注册成功之后才开始接收请求，
Nacos 不可达时启动失败。

## 发布流程

| 行为             | 说明                                                                                     |
| ---------------- | ---------------------------------------------------------------------------------------- |
| 默认             | 只做校验并打印计划（创建 / 更新 / 跳过，以及与 Nacos 现值的 diff），不写任何东西         |
| `--apply`        | 按计划写入。先路由后项目列表，每个写入都回读比对；中途失败立即停止，并报告已经写入的资源 |
| `--offline`      | 只校验文件，不连接 Nacos（适合提交前检查）                                               |
| `--allow-remove` | 允许项目列表里减少 project。减少会让所有订阅实例卸载它，所以默认拒绝                     |
| `--env 文件`     | 检查实例 env 与 `node.json` 指向同一个通道                                               |

- **version**：数据面忽略与当前版本号相同的候选。文件里的 `version` 是下限，实际发布值取
  `max(文件 version, Nacos 线上 version + 1)`，忘记改版本号不会变成一次被静默忽略的更新。
- **移除 project**：从 `node.json` 的 `projects` 删掉并删除对应路由文件，再带 `--allow-remove` 发布。
  它的路由 Data ID 仍留在 Nacos（没有实例订阅），需要时在 Nacos 控制台删除。
- **回滚**：把文件恢复成上一版内容后重新 `--apply`，版本号会自动抬高。不要手工改 Nacos 上的内容：
  数据面遇到无法编译的候选会保留旧快照并计入 `access_server_config_projects{state="rejected"}`，
  而一份格式合法但内容错误的配置会被直接加载。
- **发布成功不等于已激活**：回读一致只说明内容在 Nacos 上。激活要看实例——
  `access-serverctl status`、`/metrics` 里 `rejected` 是否为 0、`access.log` 是否有该域名的记录，
  或开启 activation evidence 后查询 `/v1/activation-evidence`。

## 写路由文档

每个 `routes/<project>.json` 是数据面的 ProjectConf wire 格式，规则如下（`publish.py` 和原生校验器都会检查）：

| 项                | 要求                                                                                                                                                                       |
| ----------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `host` 策略       | 固定 `{"https": "S_NOT_MUST", "net": "S_CUSTOM"}`，其他值会被重定向或 403 拦截                                                                                             |
| Host 归属         | 一个 Host 只能出现在一个 project 里；数据面的 Host 树是全局唯一的                                                                                                          |
| `service` 路由    | `cluster` 写**逻辑集群名**：Nacos 集群名 `<zone>-<cluster>` 去掉 zone 之后的部分，例如 `zonea-default` 对应 `"default"`                                                    |
| `proxy_headers`   | 默认上游 Host 是实例地址。要透传客户端 Host（等价 nginx `$host`）用 `${strings.split(strings.toLower($header.host), ':')[0]}`；模板方言是 `strings.*` 函数，不支持方法调用 |
| `Accept-Encoding` | `"Accept-Encoding": ""` 会让上游收不到该头（等价 nginx `proxy_set_header Accept-Encoding ''`），配合 `"gzip": true` 由网关压缩                                             |
| `flush`           | 流式响应必须 `"flush": true`，否则响应会攒到结束才下发                                                                                                                     |
| `timeout`         | 默认 60 秒（等首个响应字节），长请求要显式调大                                                                                                                             |
| 文件一致性        | `node.json` 列出的 project 必须有路由文件，路由文件也必须被列出                                                                                                            |

`node.json` 的 `group` 为 `IDC-HOST` 时，Data ID 必须避开管理台「机房内域名」流程的标准名字
（`ploto.unified-access.idc.<集群>.projects` 和 `ploto.unified-access.idc.route.<project>`）。
这里的「管理台」指仓库之外、实际在用的那套控制面前后端，不是本仓库自带的 Console。那条流程每次发布都会用自己的域名表
重写前一个 Data ID，后一个则全集群共享。用带点的节点级名字，例如 `ploto.unified-access.idc.node.<节点>.projects`，
脚本会拒绝不合规的写法。

一个实例只订阅 `node.json` 对应的这一组 Data ID。管理台「机房内域名」流程发布的是它自己的
`ploto.unified-access.idc.<集群>.projects`，本包部署的实例不会加载。要让同一台机器同时承载两类域名，
需要再起一个实例（另一个端口）去订阅管理台的集群列表。

## 影子验证与切换（替换一台机器上现有的网关时）

1. **影子实例**：复制一份 env，把业务端口和 metrics 端口改成空闲端口（如 `18080` / `18081`），
   `ACCESS_SERVER_SERVICE_NAME` 改成一个临时注册名，`ACCESS_SERVER_ACCESS_LOG_DIR` 改到单独目录，然后直接前台或用
   `nohup` 启动。它和现有网关并行，不占用正式端口，也不会顶掉正式的 Nacos 注册。
2. **对比**：对每个域名各挑一条只读接口，分别请求现有网关和影子端口，比较状态码、关键响应头和响应体：
   两个端口的 Host 头一样即可（`curl -H "Host: <域名>"`）。同时确认影子的 `/metrics` 里
   `access_server_config_projects{state="rejected"}` 为 0，访问日志里有各域名的记录。
3. **切换（低峰）**：先停影子实例；让现有网关停止接入并做完在途请求；再启动 unit。空窗是两者之间的秒级时间，
   冷启动要等 Nacos 配置和注册。
4. **回滚**：停掉 unit，按原有方式把现有网关拉起来。现有网关的配置和二进制在收尾前都不要动。

## 测试

`publish.py` 只依赖 Python 3.8 以上的标准库。它决定"写什么"的规则有单元测试，不需要 Nacos 和原生校验器：

```sh
python3 -m unittest discover -s deploy/idc-access-server -p "test_*.py"
```

## 安全

- 仓库里不放真实节点的任何信息：服务器地址、内网域名、服务名、Nacos 地址、账号名都只出现在不进 git 的节点目录和目标机的 env 里。
- Nacos 凭据只从 `NACOS_USERNAME` / `NACOS_PASSWORD` 读取，不落盘、不打印；脚本直连 Nacos，不经过环境里的 HTTP 代理。
- 目标机上的 env 文件含凭据：权限 `0600`，属主为服务用户，不进 git。
- 路由文档里不要放密钥、令牌或 Cookie。
