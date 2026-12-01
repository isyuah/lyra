# `std.rand`

`Random(seed)` 用 SplitMix64 复现相同种子和调用顺序的输出。`below`、`range`、`intRange` 按离散均匀分布采样半开区间，`nextFloat64` 生成 `[0.0, 1.0)` 内的均匀二进制分数。`fill` 将连续随机字按小端写到调用方视图。

`choose` 从列表中选一个元素，空列表返回 `None`。`sample` 按位置不放回抽样并返回新列表，`shuffleInPlace` 原地洗牌。可用同一个 `Random` 复现整段抽样。

`secureFill` 和 `secureBytes` 从系统取得密码学随机数。
