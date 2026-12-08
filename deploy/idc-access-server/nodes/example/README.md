# 节点目录模板

这是一个可以直接进 git 的模板：域名用 `example.com` / `example.net`，地址用文档保留网段 `192.0.2.0/24`，
其余全是占位符。五个 project 对应五种常见形态：

| project          | 形态                                                  |
| ---------------- | ----------------------------------------------------- |
| `internal-entry` | 一个 project 声明多个 Host，全部转给同一个 Nacos 服务 |
| `llm-api`        | Nacos 服务，开 `flush` 的流式接口                     |
| `mcp-api`        | Nacos 服务                                            |
| `model-gateway`  | 静态地址上游（不经 Nacos 服务发现）                   |
| `admin-console`  | Nacos 服务                                            |

## 用它建一个真实节点

真实节点目录里有内网域名、服务器地址和服务名，**不要放进 git**。把它放在仓库之外，或者放在被忽略的目录里：

1. 复制本目录，改名为目标节点（`node.json` 的 `name`、`projectsDataId`、`routeDataIdPrefix` 要跟着改）。
2. 替换 `node.json` 的 `nacosUrl`、`namespace`，以及路由里的 Host、`service` / `addresses`。
3. 复制 `idc-access-server.env.example` 为该节点的 env，填上占位符和 Nacos 凭据（凭据只在目标机上填写）。
4. 发布前先离线校验：

   ```sh
   NODE=<真实节点目录>
   python3 deploy/idc-access-server/publish.py --node "$NODE" --offline
   python3 deploy/idc-access-server/publish.py --node "$NODE" --offline --env "$NODE/idc-access-server.env"
   ```

节点名只能用字母、数字和连字符。Data ID 里用 `node.<节点名>` 这一段，是为了和管理台「机房内域名」流程的
标准 Data ID 隔开，原因见[部署包说明](../../README.md)。
