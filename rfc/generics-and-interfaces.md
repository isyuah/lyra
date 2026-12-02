# Lyra RFC：泛型与接口

**状态：首版泛型范围、多重静态结构约束、关联类型、显式 `dyn` 接口值及可变集合不变已接受；装箱布局和高级约束另议**
**范围：** 泛型约束怎样判断、受约束成员怎样解析、代码生成策略与语言行为的边界。

## 已接受的语义

- 泛型约束使用静态结构匹配。无需单独声明 `implements`；类型只要拥有约束要求的可见成员及匹配签名，就可用于该泛型。
- 首版覆盖泛型函数、Struct、Class、Enum、集合和 `Task<T>`。`trait` 和 `T: Render` 用于表达算法需要哪些成员，不用来证明普通对象可复制或可跨域传递。
- 泛型函数中的约束成员在编译期解析。普通泛型调用不在运行时搜索任意同名成员。
- 编译器可选择单态化、共享机器码、字典传递或组合策略，但策略不得改变类型检查结果、类型/值语义或所调用的方法。
- 组合与接口用于代码复用。带状态的 Class 单继承不支持。

最小的泛型函数不需要 trait，也不需要装饰器：

```text
fn identity<T>(value: T): T { value }

val inferred = identity(7)
val explicit = identity<Int>(7)
```

`identity` 对每个 `T` 都原样返回传入值。第一行调用从实参推得 `T = Int`，第二行显式指定 `Int`，两者都返回 `7`。明确的预期结果类型也能提供推断线索；信息不足时在调用处指出缺少哪个类型参数，不默认取 `Any`。见 [RFC-0002](0002-syntax.md) 和[推断正反例](0002-syntax-cases.md)。

若实参已直接确定 `T`，外层函数要求的用户转换只作用于返回的结果。显式指定 `T` 则可能要求在传参时先转换。两者的可观察顺序，以及类型实参确定且约束满足后的重载排序，见 [RFC-0003](0003-types.md)。

只有函数要使用特定成员时才需要约束，例如：

```text
trait Render { fn render(): String }

fn draw<T: Render>(item: T): String {
    item.render()
}

class Badge {
    fn render(): String { "NEW" }
}

draw(Badge()) // 成功：Badge 的方法签名满足 Render
```

若 `Badge.render()` 返回 `Int` 而约束要求 `String`，程序必须编译失败，诊断指出实际签名与要求的差异；不能把不匹配留到运行时。

**Alpha 可用范围。** 一个类型形参可声明一个或多个命名的结构约束；同一个 `trait` 可列出多个实例方法及关联类型。签名包含方法名、具名形参及类型、结果和 `async`，形参名参与匹配，因为通过约束也可以按名称调用。关联类型在 trait 中以 `type Item` 声明，在满足约束的 Struct 或 Class 中以 `pub type Item = String` 指定；静态约束内可写 `T.Item`，具体类型也可写 `Reader.Item`。关联类型别名按类型身份解析，可引用该类型的泛型参数，并检测循环定义。约束检查要求具体类型提供 trait 所声明且从约束模块可见的关联类型；方法签名在投影后精确匹配。方法须在**泛型定义所在的模块**可见。定义检查只允许使用约束列出的方法和关联类型；实例化时检查具体类型并直接生成对该实现的调用，不做运行时反射。约束可以跨包导入或在泛型之间转发，未调用的泛型函数体同样检查。此外内置 `Eq` 与 `Hash` 是由编译器识别的结构能力，可与普通命名约束并列组合；泛型键可以写 `Key: Eq & Hash`。它们分别检查相等与哈希实现，并对 Struct、Enum、Option、Result 使用已接受的值语义；详见[语言核心的 Eq 与 Hash 规则](language-core.md)。这里不要求类型声明 `implements`，也不为普通对象增加所有权或线程资格标记。

## 泛型与动态接口的边界

泛型 Struct 和 Class 与泛型函数共用类型实参语法：

```lyra
struct Pair<First,Second>(val first: First, val second: Second)

class Cell<Item>(var value: Item, var next: Cell<Item>?) {
    static fn single(value: Item): Cell<Item> { Cell<Item>(value, None) }
    fn map<Other>(transform: (Item) -> Other): Cell<Other> {
        Cell<Other>.single(transform(value))
    }
}

val cell = Cell<String>.single("Ada")
val length = cell.map { it.size }
```

构造可以显式写 `Cell<String>(...)`，也可从实参和明确的结果目标推断。编译器先收集普通实参的类型，再用它们检查需要上下文的 `None`、空列表和 lambda；运行时仍按源码顺序求值。调用实例方法时，`Item` 固定为接收者的类型实参，方法自己的 `Other` 另行推断或显式指定。类型检查会检查尚未实例化的泛型方法；原生代码只使用具体布局。

静态方法没有实例来提供类型实参。`Cell<String>.single("Ada")` 固定了 `Item`；`Cell.single("Ada")` 可从实参或明确的结果类型推断。若要显式指定静态方法自己的类型实参，先写齐所属类型的实参，例如 `Box<Int>.from<String>(...)`。

`Pair<Int,String>` 和 `Pair<String,Int>` 是不同类型；跨模块导入别名仍指向同一个类型定义。匹配 `Pair(first: value)` 时，从被匹配值确定类型实参。Class 引用可形成递归；Struct 的内联布局不能成环。泛型 JSON/TOML 派生可以按类型形参提供 codec。

类型声明可为每个类型形参声明一个或多个结构约束，例如 `struct Card<T: Render & Identifiable>(val item: T)`。约束同时作用于类型标注、构造（含 `init`）、静态和实例方法、字段默认值以及枚举分支。方法还可对自己的类型形参另加约束。查找满足约束的方法时使用声明约束的模块的可见性，不由调用点临时引入成员。

多个约束逐项合并：一个具体类型必须满足每个 trait 的全部要求；同名且完整签名相同的方法要求合并为一个可调用成员。若同名方法要求的签名不同，具体类型可通过重载分别满足这些要求，但泛型定义内对该名字的调用会报歧义错误，不根据调用实参猜测要依赖哪条约束。不同名称的方法仍可分别调用。类型形参之间转发约束时，检查每一条要求，不能因为另一条同名要求不同而误判类型不满足。

`enum Load<T> { Pending, Ready(T), Failed(String) }` 的每个实例共享分支集合，载荷按类型实参具体化。`Load.Ready(42)` 从载荷推断 `T`；`Load.Pending` 需要明确的目标类型，否则写 `Load<Int>.Pending`。模式仍写 `Load.Pending` 或 `Ready(value)`，由被匹配值决定类型实参；跨包导入别名不产生新的枚举身份。

静态约束可以绑定部分或全部关联类型：`T: Reader<Item=String>` 使 `T.Item` 等于 `String`，`T: Reader<Item=U>` 使它等于同签名的类型形参 `U`。实参提供的类型必须精确匹配，别名先展开；调用仍从实参和明确的结果类型推断 `T`、`U`，不从关联类型绑定反推缺失的实参。泛型之间可转发已经满足的绑定；同一类型形参的同名关联类型不能绑定成不同类型。

trait 方法签名中的 `Self` 指满足约束的类型，例如 `trait Duplicate { fn duplicate(): Self }`。这些 trait 可用于静态结构匹配，不能用于 `dyn`，因为动态接口值不公开其底层具体类型。

trait 也可声明 `static fn make(value: Int): Self`，泛型通过 `T.make(value)` 调用。方法可以定义在类型体或 `attached` 块里，按泛型约束声明模块的可见性精确匹配静态签名。静态要求只写同步签名，含静态要求的 trait 只用于泛型约束。 [attached 成员](attached-members.md)

Trait 可以声明 `fn operator +(rhs: Self): Self` 一类的静态运算符要求。泛型比较可以用内置 `T: Ord`，它也满足 `Eq`。[运算符重载与全序](operator-overloading.md)

结构约束解决“这个具体类型能否传给某个泛型函数”。它本身不解决“如何在同一集合中保存不同具体类型，然后通过共同接口动态调用”。

```text
fn draw<T: Render>(item: T) { ... }  // 每次调用有一个具体 T
val items: List<dyn Render>         // 元素可来自不同具体类型
```

异构集合用显式接口值 `dyn Render`。把具体值显式转成该接口值时，编译器检查可见成员的签名；经接口值调用按实际类型分派。可写的 `List<Badge>` 不能当作 `List<dyn Render>`，否则另一个调用者可以向原列表写入非 `Badge` 的值。可逐个转换元素，构造另一份异构列表。这个约束用于可写集合，与对象能否跨域共享无关。

写 `badge as dyn Render` 创建接口值。转换当场验证结构签名；重载中仅准确实现约束签名的方法进入分派表。接口方法可同步或异步，异步方法仍返回冷 `Task`。Class 保持对象身份，Struct 包装其值的副本。接口值自身也可凭可用签名显式转换为另一个接口，或作为其接口类型装箱到 `Any`。

含关联类型的动态接口须给全部成员各绑定一次，如 `dyn Reader<Item=String, Index=Int>`。绑定顺序无关，透明别名不改变身份。实现提供的关联类型必须与绑定精确相同；不同绑定不能互换，`Any` 类型检查也区分它们。调用接口方法时按绑定解析形参和结果；泛型可以写 `dyn Reader<Item=T, Index=Int>` 并从传入的接口值推断 `T`。`T: Reader` 的普通静态结构检查不变。

## 泛型方法与默认实现

```lyra
trait Codec {
    type Item
    fn prefix(): Item
    fn write<T>(value: T): Item { this.prefix() }
    fn identity<T>(value: T): T { value }
}
```

trait 方法可声明自己的类型形参和约束。实现可改类型形参名，也可接受比接口更多的类型，但不能收紧约束。带函数体的成员提供默认实现：在结构约束或 `dyn` 下调用时，优先使用可见且签名匹配的具体方法，其次使用默认体。默认体中的 `this` 仍受该 trait 约束，其成员调用遵循相同的分派规则。默认体不会给普通具体类型凭空增加成员。多个约束提供相容的同名默认体时，仅在实际调用且没有匹配的具体方法时报告歧义。

泛型方法同样可经 `dyn` 调用；与普通泛型调用一样，类型实参由调用处推断或写明。AOT 编译会为程序实际用到的接口方法和类型实参建立分派槽，接口转换与跨接口转发共用这些槽，不需要运行时重新编译方法。`Self` 出现在可调用签名时仍受前述 `dyn` 限制。

## 开放事项

- 可写集合以外的变型、递归约束和接口值的装箱布局。
- 泛型跨包编译与缓存、代码膨胀控制及用户指定特化。
- 从未绑定的静态关联类型投影反推泛型形参，以及关联类型特化规则。
- 稳定 C ABI 不直接承诺泛型签名；具体 C 导出应使用具象的包装接口，ABI 规则另行定义。

## 一致性要求

- 结构匹配成功的具体类型可传给受约束泛型，不要求手写实现声明。
- 缺少所需成员或成员签名不匹配时，编译器拒绝调用并定位到约束/实参。
- 多重约束要求全部满足；兼容的同名要求可共用，不兼容的同名调用会在泛型定义处报告歧义。
- 对同一个泛型 trait 方法以不同类型实参调用时，静态与动态分派都尊重具体覆盖、关联类型和默认实现。
- 不同泛型代码生成策略不得改变同一程序的结果或诊断类别。
- `Eq` 与 `Hash` 分别验证；包含不能哈希的资源/引用字段的 Struct 不满足默认 `Hash`，不能作为默认哈希集合的键。
- `List<Badge>` 传给固定的 `List<dyn Render>` 形参时报类型不匹配；已经转换成 `dyn Render` 的值可同置一个列表，按各自实现调用 `render()`。
