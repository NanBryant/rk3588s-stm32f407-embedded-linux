# robot_motion 无动力台架驱动

数据路径从 `motionctl` 开始。控制端发起 ioctl，内核构造带序号的 UART 帧，`motion_bridge` 在期限内向 TTY 转发。对端执行 [STM32 台架协议](../architecture/motion_bench.md)，应答经同一进程分段写回。内核完成解析与匹配后更新状态，唤醒控制端和观察者。台架固件只维护 RAM 中的左右目标。

## 所有权与接口

[UAPI 头文件](../../include/uapi/robot_motion.h)使用固定宽度字段和显式对齐。32 位兼容 ioctl 复用同一布局，当前运行测试覆盖 x86_64 和 ARM64 原生进程。设备默认权限为 `0600`，转发进程属于受信任的本机组件。CRC 和本地事务编号都不提供身份认证。

| 接口 | 使用方式 | 约束 |
|---|---|---|
| `/dev/robot_motion` | 任意多个只读描述符，最多一个可写打开实例 | 重复申请控制权返回 `EBUSY`。通过 fork 或 dup 共享的描述符属于同一打开实例 |
| `RM_IOC_STATUS` | 获取 48 字节快照，不发串口命令 | 第一次 poll 即可读。读完后等到 generation 变化再唤醒，多个更新可以合并 |
| `RM_IOC_XFER` | 提交 64 字节请求并取得应答 | 保留位为零，仅 SET 接受非零目标。即使 ioctl 成功也要检查 `RM_VALID`、`result` 和期望的状态 |
| `/dev/robot_motion_link` | 唯一转发进程以读写模式打开 | 一次读取 96 字节请求包，按原 cookie 回写一个或多个固定大小的包，每次有效字节数为 1 至 72 |
| `/sys/class/misc/robot_motion/` | `link_online`、`timeouts`、`bad_crc` | 分别表示转发端已打开、事务超时累计数、在途事务中的 CRC 错误累计数 |

`RM_LINK` 只说明转发端已经打开，不能保证串口或 STM32 正常。观察时间来自 `CLOCK_MONOTONIC`。超过 100 ms 未收到新反馈时，延迟工作或下一次状态访问清除 `RM_VALID` 和 `RM_OWNED`。结构体保留上次反馈值，监控程序按有效位决定是否展示。

## 请求与退出路径

1. QUERY 读取启动标识和会话。PREPARE 需要有效的 OFF 快照，只有同一启动标识下的新会话才能取得 `RM_OWNED`。ENABLE 仅能从 READY 发起，SET 和 HEARTBEAT 仅能从 ON 发起。后续命令号由内核递增。
2. [驱动](../../drivers/motion/device.c)用事务互斥锁限制一次只有一个在途请求，用状态互斥锁保护解析和快照。等待应答、复制用户内存时释放状态锁。转发端通过 poll 等待新请求，控制端等待完成或异常唤醒。
3. 本地事务期限为 80 ms。转发端检查绝对期限，驱动检查 cookie、帧 CRC、操作类型、完整请求回显和反馈内容。CRC 错帧可以跳过并继续接收。成功的使能或心跳若改变目标，驱动返回 `EPROTO` 并撤销控制权。迟到的包返回 `ESTALE`。
4. 超时、等待被信号中断、转发端断开分别返回 `ETIMEDOUT`、`EINTR`、`ENOLINK`。这些结果不能证明对端未收到命令。驱动不会自动重发或重新使能。
5. PREPARE 一旦提交，即使应答丢失也记住退出时需要停止。最后一个控制描述符释放时，若尚未确认 OFF 且转发端仍在线，驱动保留控制槽并尝试一次 STOP。失联时 STM32 独立检查通信期限。

## 程序入口

- [motion_bridge](../../userspace/robotd/motion_bridge.c) 先申请唯一转发端，再用原串口层以 921600、8N1 打开台架 TTY。退出时恢复串口配置。它和直连工具不能共用同一路 TTY。
- [motionctl](../../userspace/robotctl/motionctl.c) 的 `status` 和 `watch` 只读快照。`query` 主动查询一次。`bench` 完成查询、准备、使能、零目标和心跳，静默 180 ms 后再次查询，要求对端在同一启动和会话下报告通信超时、OFF 和两个零目标。
- [隔离内核测试](../test_reports/driver_simulation.md)自动创建 PTY，覆盖非零内存目标、错误反馈、SIGKILL 和卸载竞争。断开后重新打开转发端，旧描述符不能对新链路发起 ENABLE 或退出 STOP。错误长度的半帧空闲 50 ms 后，驱动在原有 80 ms 事务期限内尝试恢复后续有效应答。
- [ARM64 与实板验证](../test_reports/opi_validation.md)记录了三轮零目标会话。三轮在静默 180 ms 后查询，均返回 OFF 与通信超时原因码。
