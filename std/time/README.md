# std.time：日期、墙钟和单调钟

- `Clock.now()` 返回 UTC `DateTime`。用 `.formatUtc()` 输出日志时间，`.unixMs()` 取 Unix 毫秒。
- `Clock.monotonicMs()` 用于耗时和截止时间，起点由系统决定。不要把这个值当作 Unix 时间；异步延时沿用冷任务 `sleepMs`。
- `Date.parse("2024-02-29")` 检查 `YYYY-MM-DD` 和闰年。`DateTime.parse("2024-02-29T10:30:40.12+08:00")` 支持显式 `Z` 或 `±HH:MM`，小数秒最多九位。`date()` 和 `toString()` 使用原偏移，`formatUtc()` 转成 UTC。
- 两种解析返回 `Result`。日期采用公历的 `0001`–`9999` 年；不接受闰秒、无偏移时间、表示未知偏移的 `-00:00` 或区域时区名称。

`Duration` 以带符号整秒和非负纳秒分量保存时长。`fromParts` 归一化输入，也可从小时、分钟、秒、毫秒、微秒和纳秒构造。`Duration.parse` 接受 `-1h30m`、`250ms`、`.5s` 等文本，`toString()` 保留纳秒精度。`totalNanoseconds`、`totalMicroseconds`、`totalMilliseconds`、`totalSeconds`、`totalMinutes` 和 `totalHours` 向零取整。加减、整数乘除、绝对值和比较使用同一表示，运算溢出和除以零返回 `InvalidDuration`。`round(step, rounding:)` 从零点量化为正步长的整数倍。默认取最近倍数，中点远离零。也可显式选择向上、向下、向零、远离零、中点取偶或要求精确。

`Instant.add` 沿 UTC 时间线移动，`Date.addDays` 沿公历移动。各自的 `durationSince` 和 `daysSince` 保留方向。

`ClockSource` 提供墙钟 `now(): Instant` 和单调钟 `monotonic(): MonotonicInstant`。应用可注入 `SystemClock()` 或 `ManualClock(start)`。手动修改墙钟时，单调钟保持原值。`advance(duration)` 同时推进两个时钟，拒绝负时长和溢出。单调时间点应取自同一个时钟。任务期限使用 `Clock.monotonic()` 取得的系统单调时间点。

`TimeZone.fixed` 创建固定偏移时区，`TimeZone.fromTzif(name, bytes)` 可在 Windows 和 Linux 读取调用方提供的 TZif 数据。`TimeZone.load` 在 Linux 读取系统 IANA 时区库，在 Windows 读取随使用它的应用链接的 IANA 2026f 数据。`at(instant)` 返回当地日期时间、秒级 UTC 偏移、缩写和夏令时标记。`resolve(local)` 在时间回拨时返回按时间点排序的候选，在跳过当地时间时返回 `Gap`。TZif 尾部的规则用于最后一条显式转换以后的时间。
