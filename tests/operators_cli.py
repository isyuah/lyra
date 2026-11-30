from overloads_cli import PackageCliTest
import unittest


class Operators(PackageCliTest):
    def test_arithmetic_range_and_index(self):
        self.main('''struct Vec(val x: Int) {
    fn operator +(rhs: Self): Self { Vec(x + rhs.x) }
    fn operator -(): Self { Vec(-x) }
    fn operator ~(unused: Int): Self { this }
}
fn main(): Unit {}
''')
        self.reject('LYP0001', 4)
        self.main('''struct Vec(val x: Int) {
    fn operator +(rhs: Self): Self { Vec(x + rhs.x) }
    fn operator -(): Self { Vec(-x) }
    fn operator ~(): Self { Vec(~x) }
    fn operator !(): Bool { x == 0 }
    fn operator [](index: Int): Int { x + index }
}
operator *(factor: Int, value: Vec): Vec { Vec(factor * value.x) }
operator -(left: Vec, right: Vec): Vec { Vec(left.x - right.x) }
operator ..<(left: Vec, right: Vec): Range<Int> { left.x..<right.x }
operator ..(left: Vec, right: Vec): Range<Int> { left.x..right.x }
const combined: Int = (Vec(8) + 2 * Vec(4) - Vec(1))[1]
fn main(): Unit {
    print(combined)
    print((-Vec(9)).x)
    print((~Vec(0)).x)
    print(!Vec(0))
    for i in Vec(2)..<Vec(4) { print(i) }
    for i in Vec(4)..Vec(4) { print(i) }
}
''')
        self.runBoth('16', '-9', '-1', 'true', '2', '3', '4')

    def test_arithmetic_competes_with_implicit_numeric_conversion(self):
        self.main('''struct Amount(val cents: Int)
implicit (value: Amount): Int { print("convert"); value.cents }
operator +(left: Int, right: Amount): Int { print("overload"); left + right.cents }
fn main(): Unit {
    print(10 + Amount(5))
    print(10 - Amount(5))
}
''')
        self.runBoth('overload', '15', 'convert', '5')

    def test_member_and_top_level_candidates_can_tie(self):
        call = 'fn main(): Unit { print(Amount(1) + Amount(2)) }'
        self.main('''struct Amount(val cents: Int) {
    fn operator +(right: Self): Int { cents + right.cents }
}
operator +(left: Amount, right: Amount): Int { left.cents + right.cents }
''' + call)
        message = self.reject('LYT0019', 5, call.index('+') + 1)
        self.assertIn('Amount.operator +(Amount)', message)
        self.assertIn('operator +(Amount, Amount)', message)

    def test_module_visibility_and_ownership(self):
        self.write('app/src/price/amount.ly', '''pub struct Amount(pub val cents: Int) {
    fn operator -(): Self { Amount(-cents) }
    pub fn operator +(right: Self): Self { Amount(cents + right.cents) }
}
pub operator *(left: Int, right: Amount): Amount { Amount(left * right.cents) }
''')
        imports = 'import self.price.{Amount}\n'
        self.main(imports + 'fn main(): Unit { print((Amount(1) + 5 * Amount(7)).cents) }')
        self.runBoth('36')
        self.main(imports + 'fn main(): Unit { print((-Amount(1)).cents) }')
        self.reject('LYT0001', 2)
        self.main(imports + 'operator *(left: Int, right: Amount): Int { left }\nfn main(): Unit {}')
        self.reject('LYT0019', 2)

    def test_index_assignment_uses_a_single_receiver_and_index(self):
        self.main('''class Table(var value: Int) {
    fn operator [](index: Int): Int { print("get"); value + index }
    fn operator []=(index: Int, item: Int): Unit { print("set"); this.value = item - index }
}
fn receiver(input: Table): Table { print("receiver"); input }
fn offset(): Int { print("index"); 1 }
fn rhs(): Int { print("rhs"); 3 }
fn fail(): Int { print("throw"); throw Exception("fail") }
fn main(): Unit {
    val table = Table(0)
    receiver(table)[offset()] = rhs()
    receiver(table)[offset()] += rhs()
    try { receiver(table)[offset()] += fail() } catch { print("caught") }
    print(table.value)
}
''')
        self.runBoth('receiver', 'index', 'rhs', 'set', 'receiver', 'index', 'get', 'rhs', 'set',
                     'receiver', 'index', 'get', 'throw', 'caught', '5')

    def test_value_setter_writes_back_and_compound_works_in_constants(self):
        definition = '''struct Matrix(val item: Int) {
    fn operator [](offset: Int): Int { item + offset }
    fn operator []=(offset: Int, value: Int): Self { Matrix(value - offset) }
    fn operator +(other: Self): Self { Matrix(item + other.item) }
}
'''
        self.main(definition + '''fn update(): Int {
    var matrix = Matrix(1)
    matrix[2] += 4
    matrix += Matrix(9)
    matrix.item
}
const result: Int = update()
fn offset(): Int { print("outer index"); 0 }
fn main(): Unit {
    val matrices = [Matrix(7)]
    matrices[offset()][1] += 6
    print(matrices[0].item)
    print(result)
}
''')
        self.runBoth('outer index', '13', '14')
        self.main(definition + 'fn main(): Unit { val matrix = Matrix(0); matrix[0] = 1 }')
        self.reject('LYT0004', 6)

    def test_enum_index_setter_writes_back_to_its_receiver(self):
        source = '''enum Cell {
    Item(Int);
    fn operator [](index: Int): Int { match this { Item(n) => n + index } }
}
operator []=(cell: Cell, index: Int, value: Int): Cell { Cell.Item(value - index) }
fn calculate(): Int {
    var cell = Cell.Item(2)
    cell[1] = 12
    cell[2] += 3
    cell[0]
}
const result: Int = calculate()
fn main(): Unit { print(result); print(calculate()) }
'''
        self.main(source)
        self.runBoth('14', '14')
        self.main(source.replace('var cell', 'val cell'))
        self.assertIn('可写', self.reject('LYT0004'))

    def test_call_operator_binds_named_default_and_spread_arguments(self):
        self.main('''struct Calculator(val base: Int)
operator ()(owner: Calculator, factor: Int = 1, values: Int...): Int {
    var sum = owner.base * factor
    for value in values { sum += value }
    sum
}
struct Wrapper(val compute: Calculator)
struct Mapper(val value: Int) {
    fn operator ()(function: (Int) -> Int): Int { function(value) }
}
fn receiver(): Calculator { print("receiver"); Calculator(10) }
fn main(): Unit {
    val calculator = Calculator(4)
    print(calculator())
    print(calculator(factor: 2))
    print(receiver()(3, ...[1, 2]))
    print(Wrapper(calculator).compute(2, ...[6]))
    val mapper = Mapper(5)
    print(mapper { it * 5 })
}
''')
        self.runBoth('4', '8', 'receiver', '33', '14', '25')

    def test_ord_derivation_in_native_and_constant_expressions(self):
        self.main('''struct Key(val prefix: String, val id: Int)
enum Rank { First(Key), Middle, Last(Int) }
fn less<T: Ord>(a: T, b: T): Bool { a < b && a != b && a.compareTo(b) < 0 }
fn scenarios(): Int {
    val none: Int? = None
    val some: Int? = Some(-1)
    val ok: Result<Int,String> = Ok(40)
    val error: Result<Int,String> = Err("a")
    var count = 0
    if less(Key("é", 0), Key("猫", -1)) { count += 1 }
    if less(Key("x", -1), Key("x", 0)) { count += 1 }
    if less(Rank.First(Key("z", 0)), Rank.Middle) { count += 1 }
    if less(Rank.Last(-1), Rank.Last(0)) { count += 1 }
    if less(none, some) && None < some && some > None && less(ok, error) { count += 1 }
    if less(FrozenList([5]), FrozenList([5, 1])) && less(FrozenList([5, 8]), FrozenList([6])) { count += 1 }
    if less(1..<5, 1..5) && less('a', '猫') && less(b"\\x00", b"\\xFF") { count += 1 }
    count
}
const built: Int = scenarios()
fn main(): Unit {
    print(built)
    print(scenarios())
    print(3.compareTo(2))
    print(false < true)
    print({} >= {})
}
''')
        self.runBoth('7', '7', '1', 'true', 'true')

    def test_ord_override_and_ieee_float_comparisons(self):
        self.main('''struct Descending(val value: Int) {
    fn compareTo(other: Self): Int { print("compare"); other.value - value }
}
class Key(val id: Int) {
    fn compareTo(other: Self): Int { id.compareTo(other.id) }
}
fn main(): Unit {
    print(Descending(2) < Descending(1))
    print(Descending(1) <= Descending(1))
    print(Descending(1) > Descending(2))
    print(Descending(1) >= Descending(2))
    print(Key(0) < Key(1))
    val zero = 0.0
    val nan = zero / zero
    print(nan < zero || nan <= zero || nan > zero || nan >= zero)
}
''')
        self.runBoth('compare', 'true', 'compare', 'true', 'compare', 'true', 'compare', 'true', 'true', 'false')
        self.main('fn less<T: Ord>(a: T, b: T): Bool { a < b }\nfn main(): Unit { print(less(1.0, 2.0)) }')
        self.reject('LYG0005', 2)
        self.main('''struct Key(val id: Int) { fn equals(other: Self): Bool { true } }
fn main(): Unit { print(Key(1) < Key(2)) }
''')
        self.assertIn('compareTo', self.reject('LYT0006', 2))

    def test_trait_operator_binds_the_required_signature(self):
        self.main('''trait Addable { fn operator +(rhs: Self): Self }
fn sum<T: Addable>(left: T, right: T): T { left + right }
fn forward<T: Addable>(left: T, right: T): T { sum(left, right) }
struct Count(val n: Int) {
    fn operator +(rhs: Self): String { "different result" }
}
operator +<T>(left: Pair<T>, rhs: Pair<T>): Pair<T> { Pair(rhs.value) }
struct Pair<T>(val value: T)
operator +(left: Count, rhs: Count): Count { Count(left.n + rhs.n) }
const result: Int = sum(Count(1), Count(9)).n
fn main(): Unit {
    print(result)
    print(forward(15, 8))
    print(sum(Pair(3), Pair(9)).value)
}
''')
        self.runBoth('10', '23', '9')

    def test_trait_operator_defaults_and_other_operator_forms(self):
        self.main('''trait Defaults { fn operator ~( ): Int { 42 } }
trait ReadWrite {
    fn operator [](offset: Int): Int
    fn operator []=(offset: Int, value: Int): Unit
    fn operator ()(amount: Int): Int
}
fn invert<T: Defaults>(item: T): Int { ~item }
fn update<T: ReadWrite>(item: T): Int { item[0] += 5; item(amount: 2) }
class Table(var n: Int) {
    fn operator [](offset: Int): Int { n }
    fn operator []=(offset: Int, value: Int): Unit { this.n = value }
    fn operator ()(amount: Int): Int { n * amount }
}
fn main(): Unit {
    print(invert(Table(3)))
    print(update(Table(7)))
}
''')
        self.runBoth('42', '24')

    def test_trait_operator_diagnostics(self):
        cases = (
            ('fn missing<T>(left: T, right: T): T { left + right }\nfn main(): Unit {}', 'LYT0001'),
            ('trait Add { fn operator +(rhs: Self): Self }\nfn apply<T: Add>(item: T): T { item + item }\nfn main(): Unit { val _ = apply(true) }', 'LYG0005'),
            ('trait Read { fn operator [](index: Int): Int }\nfn deny(value: dyn Read): Unit {}\nfn main(): Unit {}', 'LYG0007'),
        )
        for source, code in cases:
            self.main(source)
            self.reject(code)

    def test_compound_write_preserves_gc_values_across_await(self):
        self.main('''struct Text(val prefix: String, val payload: String, val suffix: String) {
    fn operator +(other: Self): Self { Text(prefix, payload + other.payload, suffix) }
}
struct Buffer(val item: Text) {
    fn operator [](index: Int): Text { item }
    fn operator []=(index: Int, value: Text): Self { Buffer(value) }
}
class Holder(var buffer: Buffer)
fn holder(value: Holder): Holder { print("receiver"); value }
fn offset(): Int { print("index"); 0 }
async fn fetchText(owner: Holder): Text {
    owner.buffer = Buffer(Text("", "replaced", ""))
    await sleepMs(1)
    gcCollect()
    Text("", "right", "")
}
async fn main(): Unit {
    val obj = Holder(Buffer(Text("<", "le" + "ft", ">")))
    holder(obj).buffer[offset()] += await fetchText(obj)
    print(obj.buffer.item.prefix + obj.buffer.item.payload + obj.buffer.item.suffix)
}
''')
        self.runBoth('receiver', 'index', '<leftright>')

    def test_binary_bitwise_and_compound_operator_symbols(self):
        self.main('''struct Bits(val n: UInt8) {
    fn operator &(right: Self): Self { Bits(n & right.n) }
    fn operator |(right: Self): Self { Bits(n | right.n) }
    fn operator ^(right: Self): Self { Bits(n ^ right.n) }
    fn operator <<(bits: Int): Self { Bits(n << bits) }
    fn operator >>(bits: Int): Self { Bits(n >> bits) }
    fn operator /(right: Self): Self { Bits(n / right.n) }
    fn operator %(right: Self): Self { Bits(n % right.n) }
}
fn main(): Unit {
    var value = Bits(7)
    value &= Bits(3)
    value <<= 2
    value ^= Bits(5)
    value >>= 1
    value |= Bits(2)
    print((value / Bits(2)).n)
    print((value % Bits(2)).n)
}
''')
        self.runBoth('3', '0')

    def test_top_level_operators_participate_in_type_macros_and_decorators(self):
        self.write('app/src/.typedMacros/report.ly', '''fn report(target: String, argument: String): Syntax {
    syntaxCode("pub fn resultType(): String { " + macroQuote(syntaxText(syntaxResultType())) + " }")
}
''')
        self.write('app/src/values/.decorators/logCall.ly', '''fn logCall(target: String, argument: String): Syntax {
    syntaxAround(quote { print("operator"); }, syntaxCode(""), syntaxCode(""))
}
''')
        self.write('app/src/values/value.ly', '''pub struct Value(pub val n: Int) {
    @logCall
    pub fn operator +(rhs: Self): Self { Value(n + rhs.n) }
}
@logCall
pub operator *(left: Value, right: Int): Int { left.n * right }
''')
        self.main('''import self.values.{Value}
#report(export resultType)
fn calculate() { (Value(1) + Value(2)) * 4 }
fn main(): Unit { print(resultType()); print(calculate()) }
''')
        self.runBoth('Int', 'operator', 'operator', '12')

    def test_long_operator_chains_use_builtin_member_and_trait_dispatch(self):
        builtin = ' + '.join(['1'] * 80)
        member = ' + '.join(['Count(2)'] * 80)
        bound = ' + '.join(['item'] * 80)
        self.main('''trait Addable { fn operator +(rhs: Self): Self }
struct Count(val n: Int) {
    fn operator +(rhs: Self): Self { Count(n + rhs.n) }
}
''' + f'''fn total<T: Addable>(item: T): T {{ {bound} }}
fn main(): Unit {{
    print({builtin})
    print(({member}).n)
    print(total(Count(3)).n)
}}
''')
        self.runBoth('80', '160', '240')


if __name__ == '__main__':
    unittest.main()
