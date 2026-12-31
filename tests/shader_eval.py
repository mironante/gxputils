"""Evaluate the Cg and GLSL subset used by the tests with double precision.

run(source, uniforms, inputs) returns a dictionary of outputs by semantic.
Fragment inputs are looked up by semantic and vertex inputs by name. Textures
are a fixed function of the sampler name and coordinate. A discarded fragment
returns {"discard": True}. Unknown syntax raises an exception.
"""
import math
import re

TOKEN = re.compile(r"\s+|//[^\n]*|/\*.*?\*/|#[^\n]*|"
                   r"(?P<number>(?:\d+\.\d*|\.\d+|\d+)(?:[eE][+-]?\d+)?[fFhHuU]?)|(?P<name>[A-Za-z_]\w*)|"
                   r"(?P<op>\+\+|--|&&|\|\||[-+*/<>=!]=|[-+*/<>=!?:;,.(){}\[\]])", re.S)
SCALARS = {"float", "half", "fixed", "int", "bool", "void", "uint"}
VECTOR = re.compile(r"(?:float|half|fixed|int|bool)([1-4])$|[bi]?vec([2-4])$")
MATRIX = re.compile(r"(?:float|half)([2-4])x([2-4])$|mat([2-4])$")
QUALIFIERS = {"uniform", "const", "in", "out", "inout", "static", "varying", "highp", "mediump", "lowp"}


class Flow(Exception):
    pass


class Return(Flow):
    pass


class Break(Flow):
    pass


class Continue(Flow):
    pass


class Discard(Flow):
    pass


class Matrix(list):
    """Rows of a matrix as stored in consecutive uniform vectors."""


def tokens(text):
    result, at = [], 0
    while at < len(text):
        match = TOKEN.match(text, at)
        if not match:
            raise SyntaxError(f"unexpected text {text[at:at + 30]!r}")
        if match.lastgroup:
            result.append((match.lastgroup, match.group()))
        at = match.end()
    return result + [("end", "")]


def lift(function):
    """Apply a scalar function to every component, repeating scalar arguments."""
    def apply(*args):
        width = max((len(a) for a in args if isinstance(a, list)), default=0)
        if not width:
            return function(*args)
        if any(isinstance(a, list) and len(a) != width for a in args):
            raise TypeError("mismatched vector widths")
        return type(next(a for a in args if isinstance(a, list)))(
            apply(*(a[i] if isinstance(a, list) else a for a in args)) for i in range(width))
    return apply


def dot(a, b):
    a, b = (v if isinstance(v, list) else [v] for v in (a, b))
    if len(a) != len(b):
        raise TypeError("mismatched dot widths")
    return sum(x * y for x, y in zip(a, b))


def transpose(m):
    return Matrix(list(row) for row in zip(*m))


def mul(a, b):
    if isinstance(a, Matrix) and isinstance(b, Matrix):
        return Matrix([dot(row, column) for column in transpose(b)] for row in a)
    if isinstance(a, Matrix):
        return [dot(row, b) for row in a]
    if isinstance(b, Matrix):
        return [dot(a, column) for column in transpose(b)]
    return lift(lambda x, y: x * y)(a, b)


def texture(sampler, uv):
    seed = sum(ord(c) for c in sampler) % 7 + 1
    x, y = uv[:2]
    return [0.31 * x + 0.17 * y + 0.05 * seed, 0.23 - 0.41 * x * y + 0.07 * seed,
            0.13 * x * x + 0.29 * y, 0.52 + 0.11 * x - 0.19 * y * seed]


def divide(a, b):
    if b:
        return a / b
    return math.nan if not a else math.copysign(math.inf, a)


def logarithm(x, function):
    return function(x) if x > 0 else math.nan if x else -math.inf  # exp2(y * log2(0)) is pow(0, y)


def power(a, b):
    if a > 0:
        return math.pow(a, b)
    return math.nan if a or not b else 0.0 if b > 0 else math.inf


def clamp(x, low, high):
    return min(max(x, low), high)


def smoothstep(low, high, x):
    t = clamp(divide(x - low, high - low), 0.0, 1.0)
    return t * t * (3 - 2 * t)


def texture_level(sampler, uv, level):
    """The level moves the coordinate, so that a wrong one shows."""
    return texture(sampler, [uv[0] + 0.37 * level, uv[1] - 0.21 * level])


def slope(axis):
    """Derivatives only have to differ from each other and between coordinates."""
    return lift(lambda x: 0.25 * x + axis)


def texture_gradient(sampler, uv, x=None, y=None):
    """Derivatives of the coordinate itself give the texel of a plain lookup, others move it."""
    if x is None:
        return texture(sampler, uv)
    off = [a - b for a, b in zip(list(x[:2]) + list(y[:2]), slope(1.0)(uv[:2]) + slope(2.0)(uv[:2]))]
    return texture(sampler, [uv[0] + 0.7 * off[0] - 0.3 * off[2], uv[1] + 0.4 * off[1] + 0.9 * off[3]])


def texture_bias(sampler, uv, bias=0.0):
    return texture(sampler, [uv[0] - 0.13 * bias, uv[1] + 0.29 * bias])


FUNCTIONS = {
    "dot": dot, "mul": mul, "transpose": transpose, "tex2D": texture_gradient, "tex2Dgrad": texture_gradient, "textureGrad": texture_gradient, "texture": texture_bias,
    "textureLod": texture_level,
    "tex2Dlod": lambda s, c: texture_level(s, c, c[3]),
    "tex2Dbias": lambda s, c: texture_bias(s, c, c[3]),
    "ddx": slope(1.0), "ddy": slope(2.0), "dFdx": slope(1.0), "dFdy": slope(2.0),
    "cross": lambda a, b: [a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]],
    "length": lambda a: math.sqrt(dot(a, a)),
    "distance": lambda a, b: math.sqrt(dot(*[lift(lambda x, y: x - y)(a, b)] * 2)),
    "normalize": lambda a: [divide(x, math.sqrt(dot(a, a))) for x in a],
    "reflect": lambda i, n: [x - 2 * dot(i, n) * y for x, y in zip(i, n)],
    "any": lambda a: any(a) if isinstance(a, list) else bool(a),
    "all": lambda a: all(a) if isinstance(a, list) else bool(a),
}
FUNCTIONS.update({name: lift(f) for name, f in {
    "min": min, "max": max, "abs": abs, "floor": math.floor, "ceil": math.ceil, "pow": power, "clamp": clamp,
    "saturate": lambda x: clamp(x, 0.0, 1.0), "sqrt": lambda x: math.sqrt(x) if x >= 0 else math.nan,
    "rsqrt": lambda x: power(x, -0.5), "inversesqrt": lambda x: power(x, -0.5), "sign": lambda x: (x > 0) - (x < 0),
    "frac": lambda x: x - math.floor(x), "fract": lambda x: x - math.floor(x), "exp": math.exp,
    "round": lambda x: math.floor(x + 0.5),
    "exp2": lambda x: 2.0 ** x, "log2": lambda x: logarithm(x, math.log2),
    "log": lambda x: logarithm(x, math.log), "sin": math.sin, "cos": math.cos, "tan": math.tan,
    "lerp": lambda a, b, t: a + (b - a) * t, "mix": lambda a, b, t: a + (b - a) * t,
    "step": lambda a, x: float(x >= a), "smoothstep": smoothstep, "mad": lambda a, b, c: a * b + c,
    "fma": lambda a, b, c: a * b + c,
}.items()})
# In Cg the first argument decides the type of the result, so a scalar there takes one lane of the others.
SCALAR_FIRST = ("min", "max", "pow", "step", "lerp", "clamp", "smoothstep")
OPERATORS = {name: lift(f) for name, f in {
    "+": lambda a, b: a + b, "-": lambda a, b: a - b, "*": lambda a, b: a * b, "/": divide,
    "<": lambda a, b: a < b, ">": lambda a, b: a > b, "<=": lambda a, b: a <= b, ">=": lambda a, b: a >= b,
    "==": lambda a, b: a == b, "!=": lambda a, b: a != b,
    "&&": lambda a, b: bool(a) and bool(b), "||": lambda a, b: bool(a) or bool(b),
}.items()}
LEVELS = (("||",), ("&&",), ("==", "!="), ("<", ">", "<=", ">="), ("+", "-"), ("*", "/"))


def convert(name, value):
    """Convert to a declared type, truncating vectors and repeating scalars."""
    matrix, vector = MATRIX.match(name), VECTOR.match(name)
    if matrix:
        rows, columns = (int(n) for n in (matrix[1] or matrix[3], matrix[2] or matrix[3]))
        return Matrix(list(row[:columns]) for row in value[:rows])
    if vector:
        width = int(vector[1] or vector[2])
        if not isinstance(value, list):
            return [value] * width
        if len(value) < width:
            raise TypeError(f"cannot widen to {name}")
        return list(value[:width])
    if name in SCALARS:
        value = value[0] if isinstance(value, list) else value
        return bool(value) if name == "bool" else int(value) if name in ("int", "uint") else float(value)
    return value


class Parser:
    def __init__(self, text):
        self.tokens = tokens(text)
        self.at = 0
        self.structs, self.functions, self.globals = {}, {}, []
        while self.peek() != "":
            self.top()

    def peek(self, ahead=0):
        return self.tokens[min(self.at + ahead, len(self.tokens) - 1)][1]

    def take(self, value=None):
        kind, text = self.tokens[self.at]
        if value is not None and text != value:
            raise SyntaxError(f"expected {value!r}, found {text!r}")
        self.at += 1
        return text

    def accept(self, value):
        if self.peek() == value:
            self.at += 1
            return True
        return False

    def is_type(self, name):
        return name in SCALARS or name == "sampler2D" or name in self.structs or \
            bool(VECTOR.match(name) or MATRIX.match(name))

    def qualifiers(self):
        found = set()
        while True:
            if self.accept("layout"):
                self.take("(")
                while not self.accept(")"):
                    found.add(self.take())
            elif self.peek() in QUALIFIERS:
                found.add(self.take())
            else:
                return found

    def declarator(self, type_name):
        """Return type, name, array size and semantic."""
        name, size, semantic = self.take(), None, None
        if self.accept("["):
            size = int(self.take())
            self.take("]")
        if self.accept(":"):
            semantic = self.take()
            if self.accept("("):
                self.take()
                self.take(")")
        return type_name, name, size, semantic

    def members(self):
        self.take("{")
        result = []
        while not self.accept("}"):
            self.qualifiers()
            type_name = self.take()
            while True:
                result.append(self.declarator(type_name))
                if not self.accept(","):
                    break
            self.take(";")
        return result

    def top(self):
        qualifiers = self.qualifiers()
        if self.accept(";"):
            return
        if self.accept("struct"):
            name = self.take()
            self.structs[name] = self.members()
            self.take(";")
            return
        type_name = self.take()
        if self.peek() == "{":
            members = self.members()
            self.globals.append(("block", self.take(), members, qualifiers))
            self.take(";")
            return
        if self.peek(1) == "(":
            name = self.take()
            self.take("(")
            parameters = []
            while not self.accept(")"):
                found = self.qualifiers()
                if self.accept("void"):
                    continue
                parameters.append(self.declarator(self.take()) + (found,))
                self.accept(",")
            semantic = self.take() if self.accept(":") else None
            self.functions[name] = (type_name, parameters, self.block(), semantic)
            return
        while True:
            declared = self.declarator(type_name)
            value = self.expression() if self.accept("=") else None
            # A constant without a value is a uniform in Cg.
            blank = value is None and "const" in qualifiers and "static" not in qualifiers
            self.globals.append(("variable", declared, value, {*qualifiers, "uniform"} if blank else qualifiers))
            if not self.accept(","):
                break
        self.take(";")

    def block(self):
        if not self.accept("{"):
            return [self.statement()]
        result = []
        while not self.accept("}"):
            result.append(self.statement())
        return result

    def simple(self):
        """Parse a declaration, assignment or expression without a semicolon."""
        self.qualifiers()
        if self.is_type(self.peek()) and self.tokens[self.at + 1][0] == "name":
            type_name, items = self.take(), []
            while True:
                _, name, size, _ = self.declarator(type_name)
                items.append((name, size, self.expression() if self.accept("=") else None))
                if not self.accept(","):
                    return "declare", type_name, items
        target = self.expression()
        op = self.peek()
        if op in ("=", "+=", "-=", "*=", "/="):
            self.take()
            value = self.expression()
            return "assign", target, value if op == "=" else ("binary", op[0], target, value)
        if op in ("++", "--"):
            self.take()
            return "assign", target, ("binary", op[0], target, ("number", 1))
        return "expression", target

    def statement(self):
        if self.peek() == "{":
            return "block", self.block()
        if self.accept(";"):
            return "block", []
        if self.accept("if"):
            self.take("(")
            test = self.expression()
            self.take(")")
            yes = self.block()
            return "if", test, yes, self.block() if self.accept("else") else []
        if self.accept("while"):
            self.take("(")
            test = self.expression()
            self.take(")")
            return "loop", None, test, None, self.block()
        if self.accept("do"):
            body = self.block()
            self.take("while")
            self.take("(")
            test = self.expression()
            self.take(")")
            self.take(";")
            return "loop", None, test, None, body, True
        if self.accept("for"):
            self.take("(")
            first = None if self.peek() == ";" else self.simple()
            self.take(";")
            test = ("number", 1) if self.peek() == ";" else self.expression()
            self.take(";")
            step = None if self.peek() == ")" else self.simple()
            self.take(")")
            return "loop", first, test, step, self.block()
        for word in ("break", "continue", "discard"):
            if self.accept(word):
                self.take(";")
                return (word,)
        if self.accept("return"):
            value = None if self.peek() == ";" else self.expression()
            self.take(";")
            return "return", value
        result = self.simple()
        self.take(";")
        return result

    def expression(self):
        test = self.binary(0)
        if not self.accept("?"):
            return test
        yes = self.expression()
        self.take(":")
        return "select", test, yes, self.expression()

    def binary(self, level):
        if level == len(LEVELS):
            return self.unary()
        left = self.binary(level + 1)
        while self.peek() in LEVELS[level]:
            left = "binary", self.take(), left, self.binary(level + 1)
        return left

    def unary(self):
        if self.accept("-"):
            return "binary", "-", ("number", 0), self.unary()
        if self.accept("+"):
            return self.unary()
        if self.accept("!"):
            return "not", self.unary()
        if self.peek() == "(" and self.is_type(self.peek(1)) and self.peek(2) == ")":
            self.take()
            name = self.take()
            self.take(")")
            return "cast", name, self.unary()
        return self.postfix()

    def postfix(self):
        kind, text = self.tokens[self.at]
        self.at += 1
        if text == "(":
            value = self.expression()
            self.take(")")
        elif kind == "number":
            text = text.rstrip("fFhHuU")
            value = "number", int(text) if text.isdigit() else float(text)
        elif kind == "name" and self.accept("("):
            args = []
            while not self.accept(")"):
                args.append(self.expression())
                self.accept(",")
            value = "call", text, args
        elif kind == "name":
            value = "name", text
        else:
            raise SyntaxError(f"unexpected {text!r}")
        while True:
            if self.accept("."):
                value = "member", value, self.take()
            elif self.accept("["):
                value = "index", value, self.expression()
                self.take("]")
            else:
                return value


class Machine:
    def __init__(self, program, uniforms):
        self.program = program
        self.uniforms = uniforms
        self.globals = {"true": True, "false": False}
        self.steps = 0

    def zero(self, type_name, size=None):
        if size is not None:
            return [self.zero(type_name) for _ in range(size)]
        if type_name in self.program.structs:
            return {n: self.zero(t, s) for t, n, s, _ in self.program.structs[type_name]}
        matrix = MATRIX.match(type_name)
        if matrix:
            return Matrix([0.0] * int(matrix[2] or matrix[3]) for _ in range(int(matrix[1] or matrix[3])))
        return convert(type_name, 0.0)

    def value(self, node, scope):
        kind = node[0]
        if kind == "number":
            return node[1]
        if kind == "name":
            for names in (scope, self.globals):
                if node[1] in names:
                    return names[node[1]]
            raise NameError(node[1])
        if kind == "binary":
            left = self.value(node[2], scope)
            right = self.value(node[3], scope)
            if node[1] == "*" and self.glsl and (isinstance(left, Matrix) or isinstance(right, Matrix)):
                # GLSL stores columns, so a product in memory order is reversed.
                return mul(right, left)
            return OPERATORS[node[1]](left, right)
        if kind == "not":
            return lift(lambda x: not x)(self.value(node[1], scope))
        if kind == "select":
            test = self.value(node[1], scope)
            if isinstance(test, list):
                return lift(lambda c, a, b: a if c else b)(test, self.value(node[2], scope), self.value(node[3], scope))
            arms = [self.value(node[i], scope) for i in (2, 3)]
            width = max(len(a) if isinstance(a, list) else 0 for a in arms)
            chosen = arms[0] if test else arms[1]
            return [chosen] * width if width and not isinstance(chosen, list) else chosen
        if kind == "cast":
            return convert(node[1], self.value(node[2], scope))
        if kind == "member":
            base = self.value(node[1], scope)
            if isinstance(base, dict):
                return base[node[2]]
            if re.fullmatch(r"(_[1-4][1-4])+", node[2]):  # elements of a matrix, counted from 1
                picked = [base[int(e[0]) - 1][int(e[1]) - 1] for e in node[2][1:].split("_")]
                return picked[0] if len(picked) == 1 else picked
            lanes = ["xyzwrgba".index(c) % 4 for c in node[2]]
            base = base if isinstance(base, list) else [base]
            return base[lanes[0]] if len(lanes) == 1 else [base[i] for i in lanes]
        if kind == "index":
            return self.value(node[1], scope)[int(self.value(node[2], scope))]
        name, args = node[1], [self.value(a, scope) for a in node[2]]
        if name in self.program.functions:
            return self.call(name, args)
        if name in FUNCTIONS:
            if not self.glsl and name in SCALAR_FIRST and not isinstance(args[0], list):
                args = [a[0] if isinstance(a, list) else a for a in args]
            return FUNCTIONS[name](*args)
        if name == "clip":
            if any(x < 0 for x in (args[0] if isinstance(args[0], list) else args)):
                raise Discard
            return None
        if not self.program.is_type(name):
            raise NameError(f"unknown function {name}")
        if len(args) == 1:
            return convert(name, args[0])
        flat = [x for a in args for x in (a if isinstance(a, list) else [a])]
        matrix = MATRIX.match(name)
        if matrix:
            columns = int(matrix[2] or matrix[3])
            flat = [x for a in flat for x in (a if isinstance(a, list) else [a])]
            return Matrix(flat[i:i + columns] for i in range(0, len(flat), columns))
        if len(flat) != int((VECTOR.match(name) or [0, 0])[1] or VECTOR.match(name)[2]):
            raise TypeError(f"wrong component count for {name}")
        return flat

    def assign(self, target, value, scope):
        kind = target[0]
        if kind == "name":
            names = scope if target[1] in scope else self.globals
            old = names[target[1]]
            names[target[1]] = [value] * len(old) if isinstance(old, list) and not isinstance(value, list) else value
        elif kind == "index":
            self.value(target[1], scope)[int(self.value(target[2], scope))] = value
        else:
            base = self.value(target[1], scope)
            if isinstance(base, dict):
                old = base[target[2]]
                base[target[2]] = [value] * len(old) if isinstance(old, list) and not isinstance(value, list) else value
                return
            for i, c in enumerate(target[2]):
                base["xyzwrgba".index(c) % 4] = value[i] if isinstance(value, list) else value

    def execute(self, body, scope):
        for node in body:
            self.steps += 1
            if self.steps > 4000:
                raise RuntimeError("evaluation limit")
            kind = node[0]
            if kind == "declare":
                for name, size, value in node[2]:
                    scope[name] = self.zero(node[1], size) if value is None else \
                        convert(node[1], self.value(value, scope))
            elif kind == "assign":
                value = self.value(node[2], scope)
                self.assign(node[1], list(value) if type(value) is list else value, scope)
            elif kind == "expression":
                self.value(node[1], scope)
            elif kind == "block":
                self.execute(node[1], scope)
            elif kind == "if":
                self.execute(node[2] if self.value(node[1], scope) else node[3], scope)
            elif kind == "loop":
                if node[1]:
                    self.execute([node[1]], scope)
                entered = len(node) > 5  # A do loop runs before its first test.
                while entered or self.value(node[2], scope):
                    entered = False
                    try:
                        self.execute(node[4], scope)
                    except Break:
                        break
                    except Continue:
                        pass
                    if node[3]:
                        self.execute([node[3]], scope)
                    self.steps += 1
                    if self.steps > 4000:
                        raise RuntimeError("evaluation limit")
            elif kind == "return":
                raise Return(None if node[1] is None else self.value(node[1], scope))
            else:
                raise {"break": Break, "continue": Continue, "discard": Discard}[kind]()

    def call(self, name, args):
        type_name, parameters, body, _ = self.program.functions[name]
        scope = {p[1]: convert(p[0], a) for p, a in zip(parameters, args)}
        try:
            self.execute(body, scope)
        except Return as result:
            return result.args[0] if type_name == "void" else convert(type_name, result.args[0])
        return None

    def load(self, type_name, size, value):
        """Read a uniform by its declared shape. Matrices may be row arrays."""
        if size is not None:
            return [convert(type_name, row) for row in value]
        return convert(type_name, Matrix(value) if MATRIX.match(type_name) else value)

    def run(self, inputs):
        outputs = []
        self.glsl = "gl_Position" in str(self.program.functions) or \
            any("out" in g[3] for g in self.program.globals)
        for item in self.program.globals:
            if item[0] == "block":
                self.globals[item[1]] = {n: self.load(t, s, self.uniforms[n]) for t, n, s, _ in item[2]}
                continue
            (type_name, name, size, _), value, qualifiers = item[1:]
            key = name.removeprefix("gxp")
            if type_name == "sampler2D":
                self.globals[name] = name
            elif "out" in qualifiers:
                self.globals[name] = self.zero(type_name)
                outputs.append(name)
            elif "in" in qualifiers:
                self.globals[name] = convert(type_name, inputs[key])
            elif "uniform" in qualifiers:
                self.globals[name] = self.load(type_name, size, self.uniforms[name])
            else:
                self.globals[name] = self.zero(type_name, size) if value is None else \
                    convert(type_name, self.value(value, {}))
        type_name, parameters, body, semantic = self.program.functions["main"]
        scope, returned = {}, None
        for kind, name, size, tag, qualifiers in parameters:
            if kind in self.program.structs:
                scope[name] = {n: convert(t, inputs[tag if tag in inputs else n])
                               for t, n, _, tag in self.program.structs[kind]}
            elif "uniform" in qualifiers and kind == "sampler2D":
                scope[name] = name
            elif "uniform" in qualifiers:
                scope[name] = self.load(kind, size, self.uniforms[name])
            elif "out" in qualifiers:
                scope[name] = self.zero(kind)
                outputs.append((name, tag))
            else:
                scope[name] = convert(kind, inputs[tag if tag in inputs else name])
        if self.glsl:
            self.globals["gl_Position"] = None
        try:
            self.execute(body, scope)
        except Return as result:
            returned = result.args[0]
        except Discard:
            return {"discard": True}
        result = {}
        if type_name in self.program.structs:
            for _, name, _, tag in self.program.structs[type_name]:
                result[tag] = returned[name]
        elif type_name != "void":
            result[semantic] = convert(type_name, returned)
        for item in outputs:
            name, tag = item if isinstance(item, tuple) else (item, item.removeprefix("gxp"))
            result["COLOR" if name == "_entryPointOutput" else tag] = scope.get(name, self.globals.get(name))
        if self.globals.get("gl_Position") is not None:
            result["POSITION"] = self.globals["gl_Position"]
        return {canonical(k): v if isinstance(v, list) else [v] for k, v in result.items()}


def canonical(semantic):
    return semantic + "0" if semantic in ("COLOR", "TEXCOORD") else semantic


def run(source, uniforms, inputs):
    program = source if isinstance(source, Parser) else Parser(source)
    return Machine(program, uniforms).run(inputs)


def close(a, b, tolerance=1e-4):
    """Compare two output dictionaries. NaN only matches NaN, and infinities must be equal."""
    if a.keys() != b.keys():
        return False
    if "discard" in a:
        return True
    for key in a:
        if len(a[key]) != len(b[key]):
            return False
        for x, y in zip(a[key], b[key]):
            if x == y or math.isnan(x) and math.isnan(y):
                continue
            if not (math.isfinite(x) and math.isfinite(y)) or abs(x - y) > tolerance * max(1.0, abs(x), abs(y)):
                return False
    return True
