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


if __name__ == '__main__':
    unittest.main()
