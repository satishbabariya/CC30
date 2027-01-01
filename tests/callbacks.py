"""Random programs for run_tests.py like those of calls.py, with unions, bool,
enums and pointers as well, and with calls through function pointers in both
directions. Each program has CC30 and C functions that return a value and print
a sum of everything in their arguments."""
import os, random

C_TYPES = {"u8": "unsigned char", "i8": "signed char", "i16": "short", "u16": "unsigned short", "i32": "int", "u32": "unsigned",
           "i64": "long long", "u64": "unsigned long long", "f32": "float", "f64": "double", "usize": "size_t",
           "isize": "ptrdiff_t", "bool": "_Bool", "E8": "unsigned char", "P": "int*"}
ENUM = {1: "E8::A", 2: "E8::B", 200: "E8::C"}


def generate(seed, directory, count=20):
    """Writes main.c30, calls.c and calls.h. Returns the expected output."""
    rng = random.Random(seed)
    types = {}  # name: (is it a union, [(type of the field, length if it is an array)])
    scalars = list(C_TYPES)

    def c_type(t):
        return C_TYPES.get(t) or ("union " if types[t][0] else "struct ") + t

    def z_type(t):
        return "@raw i32*" if t == "P" else t

    def scalar(t):
        if t[0] == "f":
            return rng.randint(-999, 999) + 0.5
        if t == "bool":
            return rng.randint(0, 1)
        if t == "E8":
            return rng.choice(list(ENUM))
        if t == "P":  # an element of the array `pool` in calls.c
            return rng.randint(0, 7)
        bits = {"u8": 8, "i8": 8, "i16": 16, "u16": 16}.get(t, 32)
        return rng.randint(0, 2**bits - 1) if t[0] == "u" else rng.randint(1 - 2 ** (bits - 1), 2 ** (bits - 1) - 1)

    def parts(t):
        """A random value of type t, as [(path to a part, its type, its value)]."""
        if t in C_TYPES:
            return [("", t, scalar(t))]
        union, fields = types[t]
        chosen = [rng.randrange(len(fields))] if union else range(len(fields))
        return [(f".f{i}{f'[{j}]' if fields[i][1] else ''}{path}", s, v) for i in chosen for j in range(fields[i][1] or 1)
                for path, s, v in parts(fields[i][0])]

    def literal(t, v, c):
        if t == "P":
            return f"&pool[{v}]" if c else f"base() + {v}"
        if c:
            return str(v)
        return ("true" if v else "false") if t == "bool" else ENUM[v] if t == "E8" else str(v)

    def total(named, c):
        """Adds up all parts of [(name, parts)], each times its position."""
        terms = []
        for name, value in named:
            for path, t, _ in value:
                e = name + path
                if t == "P":
                    e = f"(double)({e} - pool)" if c else f"(f64)({e} - base())"
                else:
                    e = f"(double){e}" if c else f"(f64)(i32){e}" if t in ("bool", "E8") else f"(f64){e}"
                terms.append(f"{len(terms) + 1}.0 * {e}")
        return " + ".join(terms)

    def add(values):
        return sum((i + 1) * v for i, v in enumerate(v for value in values for *_, v in value)) + 0.0

    def c_var(t, name, value):
        return f"  {c_type(t)} {name} = {{0}};\n" + "".join(f"  {name}{p} = {literal(s, v, True)};\n" for p, s, v in value)

    def z_var(t, name, value, pad):
        if t in C_TYPES:
            return f"{pad}var {z_type(t)} {name} = {literal(t, value[0][2], False)};\n"
        return f"{pad}var {t} {name} = zero_{t}();\n" + "".join(f"{pad}{name}{p} = {literal(s, v, False)};\n" for p, s, v in value)

    header = "#include <stddef.h>\n#include <stdio.h>\nextern int pool[8];\nint *base(void);\n"
    module = "enum E8 : u8 { A = 1, B = 2, C = 200 }\nextern fn base() -> @raw i32*;\n"
    c = '#include "calls.h"\nint pool[8];\nint *base(void) { return pool; }\n'
    main, expected = "", []
    for i in range(12):
        union, name = rng.random() < 0.33, f"s{i}"
        fields = []
        for _ in range(rng.randint(1, 4)):
            t = rng.choice(["f32", "f64"] if rng.random() < 0.25 else scalars if rng.random() < 0.7 or not types else list(types))
            fields.append((t, 0 if union else rng.choice([0, 0, 0, 2, 3])))
        types[name] = (union, fields)
        kind = "union" if union else "struct"
        header += f"{kind} {name} {{ " + " ".join(f"{c_type(t)} f{j}{f'[{n}]' if n else ''};" for j, (t, n) in enumerate(fields)) + " };\n"
        module += f"{kind} {name} {{ " + " ".join(f"{z_type(t)}{f'[{n}]' if n else ''} f{j};" for j, (t, n) in enumerate(fields)) + " }\n"
        header += f"{kind} {name} zero_{name}(void);\n"
        module += f"extern fn zero_{name}() -> {name};\n"
        c += f"{kind} {name} zero_{name}(void) {{ static {kind} {name} z; return z; }}\n"
    for k in range(count):
        args = [rng.choice(scalars + list(types) * 2) for _ in range(rng.randint(1, 8))]
        ret = rng.choice(scalars + list(types) * 2)
        values, result = [parts(t) for t in args], parts(ret)
        named = [(f"a{i}", v) for i, v in enumerate(values)]
        c_params = ", ".join(f"{c_type(t)} a{i}" for i, t in enumerate(args))
        z_params = ", ".join(f"{z_type(t)} a{i}" for i, t in enumerate(args))
        names = ", ".join(n for n, _ in named)
        pointer = f"fn({', '.join(map(z_type, args))}) -> {z_type(ret)}"
        returned = total([("r", result)], True), total([("r", result)], False)
        # call<k> calls what it is given, c<k> and z<k> are the same function in C and in CC30.
        header += f"{c_type(ret)} c{k}({c_params});\nvoid call{k}({c_type(ret)} (*f)({c_params}));\n"
        module += f"extern fn c{k}({z_params}) -> {z_type(ret)};\nextern fn call{k}({pointer} f);\n"
        c += f'{c_type(ret)} c{k}({c_params}) {{\n  printf("c{k} %.1f\\n", {total(named, True)});\n{c_var(ret, "r", result)}  return r;\n}}\n'
        c += f"void call{k}({c_type(ret)} (*f)({c_params})) {{\n" + "".join(c_var(t, n, v) for t, (n, v) in zip(args, named))
        c += f'  {c_type(ret)} r = f({names});\n  printf("%.1f\\n", {returned[0]});\n}}\n'
        module += f"fn z{k}({z_params}) -> {z_type(ret)} {{\n    unsafe {{\n"
        module += f'        printf("z{k} %.1f\\n", {total(named, False)});\n{z_var(ret, "r", result, " " * 8)}        return r;\n    }}\n}}\n'
        main += "        {\n" + "".join(z_var(t, n, v, " " * 12) for t, (n, v) in zip(args, named))
        main += f"            var {pointer} f = c{k};\n            let r = f({names});\n"
        main += f'            printf("%.1f\\n", {returned[1]});\n            call{k}(z{k});\n            call{k}(c{k});\n        }}\n'
        expected += [f"{f}{k} {add(values):.1f}\n{add([result]):.1f}" for f in "czc"]
    for name, text in (("calls.h", header), ("calls.c", c), ("main.c30", f"{module}fn main() {{\n    unsafe {{\n{main}    }}\n}}\n")):
        with open(os.path.join(directory, name), "w") as f:
            f.write(text)
    return "\n".join(expected).replace("-0.0", "0.0").split("\n")
