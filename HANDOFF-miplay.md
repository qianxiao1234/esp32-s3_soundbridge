# 小米妙播（MiPlay）接收端 —— 交接文档

> 写于 2026-12-04 凌晨，从「设备搜不到」做到「稳定播放 + 音量双向」的完整记录。
> 相关提交：`f0e4280`（移植前基线）→ `99a147f`（分区扩容）→ `a6d782d` → `c45d5c0` → `9d7ce2d` → `766b5d6` → `f7203d0`（当前）

## 一、这套东西是什么

ESP32-S3 伪装成小米妙播（MiPlay）接收端，手机控制中心「妙播」面板里能直接看到并投音。
协议实现参考 **fusionplay-miplay-sdk**（Rust，AGPL-3.0-only，仓库 `~/work/myplay`），
另有一份**纯 Python 参考实现**用于快速迭代：`~/work/miplay_host/miplay_receiver.py`。

## 二、代码结构

```
components/miplay_sdk/
├── include/miplay.h           启动/停止、音量钩子
├── include/miplay_rtsp.h      RTSP 模块 + 音频 sink 回调声明
├── include/miplay_crypto.h    AES/CRC/HMAC 接口
├── src/miplay_sdk.c           编排（mdns + ctrl）
├── src/miplay_mdns.c          mDNS 广播（_mi-connect / _lyra-mdns）
├── src/miplay_ctrl.c          TCP 8899 控制通道 + 鉴权 + 命令分发
├── src/miplay_crypto.c        AES-128-CBC 信封、CRC32、HMAC-SHA256、wrap/unwrap
└── src/miplay_rtsp.c          反连 wfd、RTSP 协商、双数据通道、RTP 收取

main/miplay_audio.c            出口：MPEG-TS → PES → ADTS → esp_aac_dec → ap_usb_feed → I2S
main/main.c                    注册音量钩子、按键优先给妙播
```

开关：`CONFIG_MIPLAY_ENABLE`（`main/Kconfig.projbuild`，默认 n；烧录验证时置 y）。

## 三、协议流程（实际跑通的顺序）

```
1. mDNS 广播
   _mi-connect._udp:56666  TXT: version/apps/flags/name/idHash/dev/sec/appsData/mac
   _lyra-mdns._udp:5353    TXT: version
   实例名必须 "名字(10位后缀)"，idHash = Base64(后缀前3字符)，mac = Base64(6字节 MAC)

2. TCP 8899（手机主动连）
   设备先发 DEVICE_ID(0x28)  →  手机 GET_VERSION(0x36) → 回 0x37 + "2.1.5071614\0"
   AUTH_ACK(0x29) → 回 NOTIFY 5/6/7（mode/mediaInfoEx/state）
   SAFETY_INFO(0x14/0x00, 明文封装) → 回 SAFETY_INFO_ACK + 我方 SAFETY_AUTH 挑战
   SAFETY_AUTH(0x02, 加密) → 回 SAFETY_AUTH_ACK（HMAC-SHA256(auth_key, authMsg)）
   GET_DEVICE_INFO(0x1e) → 回 0x1f + 13 字段 TLV（前导 00 01 55）
   SET_DEVICE_INFO(0x58) → 回 0x59
   SET_POSITION(0x56) → 回 0x57
   HEART_BEAT(0x1a) → 回 0x1b   ★ 不回就 15 秒断线
   OPEN(0x00, 加密, "wfd://ip:port?mirrorMode=1") → 回 OPEN_ACK(0x01)

3. RTSP 反连 wfd 端口
   我们发 OPTIONS → 手机回 200
   手机 GET_PARAMETER（body 含 wfd_audio_codecs_v2）→ 回能力表（含 wfd_audio_codecs_v2: 15 3 3）
   收到该请求时开两条额外 TCP（image/audio），把本地端口填进 SETUP 的 MultiPort
   手机 SET_PARAMETER(wfd_trigger_method: SETUP) → 我们发 SETUP(interleaved=0-1 + MultiPort)
   SETUP 200 回来后 → 我们发 PLAY（带 Session）
   每 8 秒发一次 GET_PARAMETER 保活（Session;timeout=20）

4. 音频
   音频数据走第二条 TCP，帧格式：'$' | ch | len(BE16) | RTP
   剥 12 字节 RTP 头 → MPEG-TS(188B) → PES → ADTS AAC → esp_aac_dec → PCM → I2S
```

## 四、踩过的坑（按现象查）

| 现象 | 根因 | 修法 |
|---|---|---|
| 手机列表能看到但点不动 / 直接消失 | TXT 缺 `mac`、实例名没有 `(后缀)` 结构 | 补齐 9 个字段；实例名带 MD5(MAC) 10 位后缀 |
| 设备连上 1 秒就被踢 | 设备没先发 `DEVICE_ID(0x28)` | accept 后立即发（seq=4，14 位数字：`MD5(device_id)` 前 8 字节 %1e14） |
| 解密全是乱码 | 收发共用一个 cipher/IV | 拆 `c_in` / `c_out`，各自从 IV=key 起步 |
| 密钥算错导致解密乱码 | `inet_ntoa()` 返回静态缓冲区，`snprintf` 里调两次互相覆盖 | 各自 `strcpy` 到局部缓冲再拼 |
| OPEN 被当成安全参数应答 | `OPEN` 与 `SAFETY_INFO` 都是 0x00 | 用「是否加密」区分；SAFETY_INFO 分支加 `!was_encrypted` |
| 能出图能出声但全是噪音 | 把 `out.len`（缓冲区容量）当解码长度 | 用 `out.decoded_size` |
| 不播放也有滋滋声 | 整段 TS 盲扫 `0xFFFx`，PSI/PES 字节被当 ADTS | 按 PES 起始拆分 + ADTS 头校验（sync/layer/采样率索引/声道/帧长） |
| 15 秒左右必断 | 没回心跳 `0x1a → 0x1b` | 回空体加密应答 |
| 板子按键 0% 一按跳到 50% | `cur + delta * 5` | 改 `cur + delta`（±10%） |
| 手机音量不动板子 | 没处理 `SET_VOLUME(0x0c)` | 解析前 4 字节 BE，`ap_set_volume()`，回 `0x0d` + 回显 NOTIFY |
| 板子按键手机无反应 | 按钮任务里没接妙播分支（打补丁没匹配上，静默失败） | `main.c` 里 `miplay_session_active() && miplay_volume_button()` 置顶 |

## 五、加密细节（复刻时必须一字不差）

```
auth_key = hex(MD5("本地ip本地port远端ip远端port"，其中数字位 +0x31))
AES key  = auth_key 前 16 个字符（ASCII，不是 hex 解码）

加密信封 = 00 07 01 e0 | pad(1B) | CRC32(BE32) | ciphertext
  pad      = 16 - (plaintext % 16)，尾部补 0（不是 PKCS#7）
  CRC32    = 小米定制：MSB-first 表项再 byte-swap，初值 0xFFFFFFFF，算的是密文
  IV       = 初始为 key，之后滚动为上一块密文；收发各自一条链

封装 = keylen(1B) | key | 30(u32 LE) | datalen(1B) | data
```

## 六、怎么在本机验证

```bash
# 编译（必须 -j 1，btrfs 上并行会把编译器卡进 D 状态）
. ~/work/esp-idf/export.sh
idf.py -j 1 build

# 烧录（串口编号会变，用 by-id 稳定路径）
idf.py -p /dev/serial/by-id/usb-1a86_USB_Serial-if00-port0 -b 460800 flash

# 串口日志
python3 ~/tmp/uart_log_stable.py   # 写 /tmp/uart.log
```

Python 参考实现（迭代快，建议先用它验证协议再改固件）：

```bash
cd ~/work/miplay_host
./venv/bin/python miplay_receiver.py 'Server-Music'    # 日志 /tmp/miplay_host.log
echo "30" > /tmp/miplay_setvol                          # 手动触发一次 NOTIFY volume=30
```

## 六点五、音源互斥（2026-12-04 追加，提交 `286e49a` → `61be371`）

实现：`main/source_arbiter.{h,c}` 作为唯一仲裁者，状态 `{miplay, usb, dlna}`。

| 场景 | 妙播 | DLNA | 说明 |
|---|---|---|---|
| 空闲 | 可见可用 | 可见可用 | 谁先接管谁占位 |
| 妙播投音中 | ✓ | SSDP 不应答 + SOAP 返回 503 | `arbiter_dlna_visible()==false` |
| DLNA 播放中 | mDNS 撤销 + 8899 关闭 | ✓ | `miplay_stop()` |
| USB 接入 | 下线 | 下线 | 最高优先级 |

接线点：

- `miplay_rtsp.c` 首包 RTP → `arbiter_miplay_session(true)`（**不是** TCP 连上就算，手机后台会空连探测）
- `audio_pipe.c` `set_state(AP_STOPPED)` → `arbiter_dlna_playing(false)`
- `usb_audio.c` 真实 UAC 起停 → `arbiter_usb(true/false)`（**不能**放在 `ap_usb_start()`，妙播内部也复用它）
- `ssdp.c` M-SEARCH 前、`upnp_srv.c` 三个控制入口 → `arbiter_dlna_visible()` 守卫

两个已踩过的坑：

1. **探测连接 ≠ 占用**：手机妙播服务会周期性空连 8899，早期据此判定导致 DLNA 一直 503。
2. **`AP_TRANSITIONING` ≠ 结束**：DLNA 起播会短暂进入 TRANSITIONING，早期在 `set_state()` 里对“非 PLAYING”全部释放，导致妙播刚下线 4 秒又上线。现在只认 `AP_STOPPED`。

已知取舍：客户端“悄悄离开”（DLNA 不发 Stop、妙播保持控制连接）**不做计时推测**，由用户按复位键或下一次来源接管处理。曾试过 RTP 静默 3 秒 / SOAP 轮询 10 秒 / 8899 空闲 15 秒三种超时，均因误杀正常会话而回退（8899 加 `SO_RCVTIMEO` 还会让半帧被当成新帧，直接断连）。

## 七、已知限制

- **音频只做了 AAC-LC 48k 立体声**路径；其他码率/声道靠解码器动态适配，未逐一实测。
- **音量反向控制已通**（`NOTIFY volume` + 递增 seq），但手机 UI 对“接收端上报”的响应有延迟，属正常。
- **设备准入**依赖 HyperOS 版本，`vendor_attestation_verified=false`；万一某版本不再显示，先抓 mDNS 与 8899 首帧。
- 分区已扩到 app 4MB（`partitions.csv`），后续加功能有余量。

## 八、回滚点

```
f0e4280  baseline：移植前快照（DLNA + USB 声卡）
99a147f  分区扩容：app 4MB + storage 12MB
a6d782d  miplay 里程碑1：mDNS + 8899 骨架
c45d5c0  帧头修正 + GET_VERSION_ACK + DEVICE_ID + 实例名后缀
9d7ce2d  加解密层 + SafetyInfo/Auth 应答 + 收发独立 IV
766b5d6  PES/ADTS + 动态位深 + 手机音量下发
f7203d0  按键接入妙播 + 步进修正 ±10%
a35ab0e  交接文档
286e49a  互斥调度（USB>妙播/DLNA，探测连接不算占用）
61be371  修复：仅 AP_STOPPED 时释放 DLNA
```
