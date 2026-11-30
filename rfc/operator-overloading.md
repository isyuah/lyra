# Lyra RFC — 运算符重载与全序

## 声明与候选

Struct、Class 和 Enum 可声明实例运算符。类型定义模块也可在顶层声明运算符。实例声明的接收者为左操作数，函数体内用 `this` 访问。顶层声明须在至少一个操作数的名义类型的定义模块内。索引和调用的顶层声明须在接收者类型的定义模块内。`pub` 允许其他模块使用，引用类型即可找到可见的运算符。

```lyra
pub struct Vec(pub val x: Int, pub val y: Int) {
    pub fn operator +(rhs: Self): Self { Vec(x + rhs.x, y + rhs.y) }
    pub fn operator -(): Self { Vec(-x, -y) }
}

pub operator *(factor: Int, value: Vec): Vec {
    Vec(factor * value.x, factor * value.y)
}
```

支持前缀 `- ! ~`、二元 `+ - * / % & ^ | << >>`、区间 `.. ..<`，以及 `[]`、`[]=` 和 `()`。声明用 `:` 标注返回类型并同步执行。除 `()` 外，运算符使用固定数量的普通按值形参，`-` 按有效形参数量区分前缀和二元声明。运算符使用现有符号及优先级。短路、成员访问、类型检查与转换、基础赋值、任务和错误传播使用语言内建语义。[语法与求值顺序](0002-syntax.md#4-运算符怎样分组)

内置、实例和顶层候选按实参逐项比较匹配。实例接收者计为精确匹配，顶层声明的操作数可按普通实参规则适配。索引与调用的接收者精确匹配，索引和其他实参按各自的形参适配。结果类型可为泛型推断补充信息。若并列则报告使用处和声明位置。二元运算按书写的左右顺序各求值一次。交换两个操作数需要匹配新的签名。[普通重载规则](0003-types.md#固定参数重载逐个实参比较不算总分)

```lyra
trait Addable { fn operator +(rhs: Self): Self }
fn twice<T: Addable>(value: T): T { value + value }
```

泛型对抽象参数使用结构 Trait 中已声明的运算符签名。具体类型按该签名精确绑定实例、顶层或内置实现，并可使用 Trait 默认体。含运算符要求的 Trait 用于静态约束。

## 索引、调用与复合赋值

- `value[index]` 用 `operator []` 读取普通值。这个读取结果不提供 `in` 或 `ref` 所需的存储位置。
- `value[index] = item` 调用 `operator []=`。Class 的 setter 原地更新并返回 `Unit`。Struct 和 Enum 的 setter 返回 `Self`，将新值写回接收者所在的可写位置。
- `target op= rhs` 单次确定可写位置并读取旧值，按 `op` 计算，将结果适配成目标类型并写回。自定义索引的复合赋值先调用 getter 再求右值，最终将更新结果和同一个索引传给 setter。getter 与 setter 使用同一种索引类型和元素类型。赋值表达式的类型为 `Unit`。提前退出会跳过后续步骤。
- `value(...)` 可调用实现 `operator ()` 的值，采用普通同步调用的参数绑定，包括具名参数、默认值、变长值和尾部 lambda。顶层声明的第一个形参由接收者占用。
- 整数 `..` 与 `..<` 生成 `Range<Int>`。自定义区间可返回其他类型，`for` 使用结果类型的迭代协议。

## 相等与全序

`==`、`!=` 使用 `Eq` 及现有的 `equals` 规则。`<`、`<=`、`>`、`>=` 使用 `Ord`。`T: Ord` 同时可做 `Eq` 比较。同步实例方法 `compareTo(other: Self): Int` 返回负数、零或正数，零须当且仅当两值相等。Class 仍按身份相等，手写排序须遵守这个契约。自定义 `equals` 的值类型需要同时实现 `compareTo` 才可获得 `Ord`。[Eq 与 Hash](language-core.md#绑定与对象)

- 整数按数值，`Bool` 按 `false < true`，`Char` 按 Unicode 码点，`String` 按 UTF-8 字节字典序，`Bytes` 按无符号字节字典序，`Unit` 只有一个值。
- 字段均可全序比较的 Struct 按字段声明顺序比较。Enum 按分支声明顺序，再比较活动分支的载荷。`Range<Int>` 按 `start`、`end` 和 `inclusive` 比较。
- `Option` 按 `None < Some`，`Result` 按 `Ok < Err`，同分支比较载荷。`Result` 忽略诊断元数据。`FrozenList` 按元素字典序，前缀相等时较短者在前。这些派生要求相应的载荷或元素满足 `Ord`。
- 浮点保留 IEEE 关系比较语义，包含 NaN 的关系比较为假。浮点类型不满足 `Ord`。

运算符实现可由编译期求值器调用，沿用普通调用的纯度和受支持类型规则。[编译期求值](metaprogramming-data.md)
