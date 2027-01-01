# Linux 内核网络参数调优指南（`gb28181-gateway`）

本文档整理 `gb28181-gateway` 在 Linux 主机运行时的关键内核 socket 缓冲区与队列参数，并对照阿里云 2 核 2 GiB ECS（Ubuntu 24.04）的当前实测基线给出推荐值与依据。

---

## 1. 阿里云 ECS 当前基线（只读采集）

2027-01-01 在阿里云演示主机只读执行 `sysctl` 采得的默认配置（尚未修改）：

| 内核参数 | 当前值 | 含义与瓶颈评估 |
| :--- | :--- | :--- |
| `net.core.rmem_max` | `212992`（208 KiB） | **偏低**：内核静默截断应用层 `SO_RCVBUF` 上限 |
| `net.core.rmem_default` | `212992`（208 KiB） | **偏低**：未显式调用 `setsockopt` 的 UDP socket（如 SIP）默认接收缓冲 |
| `net.core.wmem_max` | `212992`（208 KiB） | **偏低**：UDP 发送缓冲上限，高码率 IDR / 突发写易丢包 |
| `net.core.wmem_default` | `212992`（208 KiB） | **偏低**：RTSP UDP 输出 socket 默认发送缓冲 |
| `net.core.netdev_max_backlog` | `1000` | 偏保守：多路 RTP 突发到达时软中断队列余量有限 |
| `net.core.somaxconn` | `4096` | 充足（HTTP/RTSP/TCP Passive 监听队列） |
| `net.ipv4.ip_local_port_range` | `32768 60999` | 合理：与网关默认 RTP 端口池 `10000–20000` 完全不重叠 |
| `fs.file-max` | `9223372036854775807` | 充足（进程级 `LimitNOFILE` 仍需在 systemd 单元显式放宽到 `65536`） |

---

## 2. 推荐调优值与工程依据

| 内核参数 | 当前值 | 推荐值 | 依据 |
| :--- | :--- | :--- | :--- |
| `net.core.rmem_max` | `212992` | `16777216`（16 MiB） | 网关 `RtpUdpReceiver`（`src/rtp/rtp_udp_receiver.h`）与 `RtpTcpPassiveReceiver`（`src/rtp/rtp_tcp_passive_receiver.h`）均已显式调用 `setsockopt(SO_RCVBUF, 4 MiB)`，但 Linux 在不报错的情况下会将其静默截断到 `rmem_max`（208 KiB，缩小近 20 倍）。实测 32 路 4.5 Mbps（149 Mbps 聚合）压测在 208 KiB 默认值下出现 `18 / 835,655`（0.0022%）UDP 丢包；放开到 16 MiB 可让 4 MiB `SO_RCVBUF` 真正生效，并为 1080p/4K 关键帧突发留足缓冲。 |
| `net.core.rmem_default` | `212992` | `2097152`（2 MiB） | 提升 SIP UDP（5060）及未单独设置 `SO_RCVBUF` 的 socket 抗并发注册/目录分片突发能力。 |
| `net.core.wmem_max` | `212992` | `16777216`（16 MiB） | 支撑大码率 UDP 发送突发，配合应用层策略消除发送端溢出。 |
| `net.core.wmem_default` | `212992` | `2097152`（2 MiB） | **UDP GOP 突发丢包教训**：工单 10/11 验收阶段，RTSP(UDP) 曾因 `PLAY` 单 tick 同步回放 ~500 KB 缓存 GOP，瞬时打爆 208 KiB 默认 `wmem` 导致确定性丢包与解码花屏（`MB 12 18`）。虽然 commit `05cb9ee` 已在应用层改为 UDP 跳过缓存 GOP、等待下一个实时 IDR，但单帧 1080p/4K 高码率 IDR 本身仍可达 150–300 KiB；将 `wmem_default` 提到 2 MiB 可为单帧突发留出充足安全余量。 |
| `net.core.netdev_max_backlog` | `1000` | `4096` | 多路摄像头同帧率同步发包时防止网卡软中断收包队列溢出。 |
| `net.ipv4.ip_local_port_range` | `32768 60999` | 保持 `32768 60999` | 避免系统临时端口落入 `gateway.toml` 的 `rtp_port_min..max`（`10000–20000`）。 |

### 内存安全说明（2 GiB ECS）

Linux 内核对 `SO_RCVBUF` / `SO_SNDBUF` 采用**按需分配 `sk_buff`**（而非建 socket 时一次性预占上限内存）。将 `rmem_max` / `wmem_max` 调至 16 MiB 不会导致 32 路空载即占 512 MiB 内存；稳态下每路收发队列只有少量在途包，仅在瞬时调度抖动或 I 帧突发时借用内核页吸收尖峰，事后即时归还。

---

## 3. 应用与验证步骤（需人工确认后在目标主机执行）

写入独立配置文件（避免直接修改 `/etc/sysctl.conf`）：

```bash
sudo tee /etc/sysctl.d/99-gb28181-gateway.conf >/dev/null <<'EOF'
# gb28181-gateway UDP/TCP media burst tuning
net.core.rmem_max = 16777216
net.core.rmem_default = 2097152
net.core.wmem_max = 16777216
net.core.wmem_default = 2097152
net.core.netdev_max_backlog = 4096
EOF

sudo sysctl --system
```

生效核验：

```bash
sysctl net.core.rmem_max net.core.rmem_default net.core.wmem_max net.core.wmem_default net.core.netdev_max_backlog
```

同时监控 UDP 丢包计数（`RcvbufErrors` / `SndbufErrors` 应长期不增长）：

```bash
netstat -su | grep -iE 'packet receive errors|receive buffer errors|send buffer errors'
# 或
nstat -az UdpInErrors UdpRcvbufErrors UdpSndbufErrors
```

回滚方式：

```bash
sudo rm -f /etc/sysctl.d/99-gb28181-gateway.conf
sudo sysctl --system
```
