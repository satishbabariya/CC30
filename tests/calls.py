"""A random program in CC30 and C whose functions call each other.

They pass structs and numbers of every kind, and both sides print what arrives.
generate(seed, directory) writes main.c30, calls.c and calls.h, and returns the
lines that the program has to print. With an even seed the program imports
calls.h. With an odd one it declares everything itself, and some structs have
@aligned, which an imported header cannot have.
"""
import os, random

C_NAMES = {"u8": "unsigned char", "i8": "signed char", "i16": "short", "u16": "unsigned short", "i32": "int", "u32": "unsigned int",
           "i64": "long long", "f32": "float", "f64": "double"}
PROMOTED = {"f32": "f64", "i8": "i32", "u8": "i32", "i16": "i32", "u16": "i32"}
STRUCTS, FUNCTIONS = 14, 40


def generate(seed, directory):
    rand = random.Random(seed)
    own = seed % 2 == 1
    structs = []  # each a list of (type, length of the array or 0)

    def c_type(t):
        return C_NAMES.get(t, "struct " + t)

    def leaves(t):
        """The numbers in a value of type t, as (path, type)."""
        if t in C_NAMES:
            return [("", t)]
        out = []
        for n, (field, count) in enumerate(structs[int(t[1:])]):
            for i in range(count or 1):
                index = f"[{i}]" if count else ""
                out += [(f".f{n}{index}{path}", leaf) for path, leaf in leaves(field)]
        return out

    def number(t):
        if t[0] == "f":
            return rand.randint(-99, 99) + 0.5
        return {"u8": 150, "u16": 60000, "u32": 4294967000}[t] + rand.randint(0, 99) if t[0] == "u" else -rand.randint(1, 120)

    def assign(name, t, values, indent):
        return "".join(f"{indent}{name}{path} = {v};\n" for (path, _), v in zip(leaves(t), values))

    def total(names, cast):
        """A sum that is different if any of the numbers is."""
        paths = [name + path for name, t in names for path, _ in leaves(t)]
        return "0.0" + "".join(f" + {n}.0*({cast}){p}" for n, p in enumerate(paths, 1))

    header, declared = "", ""
    for n in range(STRUCTS):
        fields = []
        for _ in range(rand.randint(1, 4)):
            t = rand.choice(list(C_NAMES)) if rand.random() < 0.5 else rand.choice(["f32", "f64"])
            if structs and rand.random() < 0.2:
                t = f"s{rand.randrange(n)}"
            fields.append((t, rand.choice([0, 0, 0, 1, 2, 3])))
        structs.append(fields)
        body = " ".join(f"{c_type(t)} f{i}{f'[{count}]' if count else ''};" for i, (t, count) in enumerate(fields))
        aligned = rand.choice([0, 0, 4, 8, 16, 64]) if own else 0
        declared += f"@aligned({aligned})\n" * bool(aligned) + f"struct s{n} {{ "
        declared += " ".join(f"{t}{f'[{count}]' if count else ''} f{i};" for i, (t, count) in enumerate(fields))
        declared += f" }}\nextern fn zero_s{n}() -> s{n};\n"
        header += f"struct {f'__attribute__((aligned({aligned}))) ' * bool(aligned)}s{n} {{ {body} }};\nstruct s{n} zero_s{n}(void);\n"

    c = '#include "calls.h"\n#include <stdarg.h>\n#include <stdio.h>\n'
    c += "".join(f"struct s{n} zero_s{n}(void) {{ struct s{n} r = {{0}}; return r; }}\n" for n in range(STRUCTS))
    module, main, expected = "", "", []
    for k in range(FUNCTIONS):
        types = [rand.choice(list(C_NAMES) + [f"s{n}" for n in range(STRUCTS)] * 2) for _ in range(rand.randint(1, 7))]
        ret = rand.choice([f"s{rand.randrange(STRUCTS)}"] * 4 + ["f32", "i32", "u32", "u8"])
        named = len(types)
        if rand.random() < 0.25:  # the others take the place of '...'
            named = rand.randint(1, len(types))
            types[named:] = [PROMOTED.get(t, t if t in C_NAMES else "f64") for t in types[named:]]
        args = [(f"a{i}", t) for i, t in enumerate(types)]
        names = ", ".join(a for a, _ in args)
        values = [[number(leaf) for _, leaf in leaves(t)] for t in types]
        result = [number(leaf) for _, leaf in leaves(ret)]
        passed = sum(n * v for n, v in enumerate((v for vs in values for v in vs), 1))
        returned = sum(n * v for n, v in enumerate(result, 1))
        c_params = ", ".join(f"{c_type(t)} {a}" for a, t in args[:named]) + (", ..." if named < len(types) else "")

        def zero(t):
            return f"({t})0" if t in C_NAMES else f"zero_{t}()"

        # CC30 calls C.
        header += f"{c_type(ret)} c{k}({c_params});\ndouble got{k}(void);\n"
        params = ", ".join(f"{t} {a}" for a, t in args[:named]) + (", ..." if named < len(types) else "")
        declared += f"extern fn c{k}({params}) -> {ret};\nextern fn got{k}() -> f64;\n"
        c += f"static double t{k};\ndouble got{k}(void) {{ return t{k}; }}\n{c_type(ret)} c{k}({c_params}) {{\n"
        if named < len(types):
            c += f"  va_list v;\n  va_start(v, a{named - 1});\n"
            c += "".join(f"  {c_type(t)} {a} = va_arg(v, {c_type(t)});\n" for a, t in args[named:])
        c += f"  t{k} = {total(args, 'double')};\n  {c_type(ret)} r = {{0}};\n{assign('r', ret, result, '  ')}  return r;\n}}\n"
        main += "        {\n" + "".join(f"            var {t} {a} = {zero(t)};\n" for a, t in args)
        main += "".join(assign(a, t, vs, " " * 12) for (a, t), vs in zip(args, values))
        main += f"            let r = c{k}({names});\n"
        main += f'            printf("c{k} %.1f %.1f\\n", got{k}(), {total([("r", ret)], "f64")});\n        }}\n'
        expected.append(f"c{k} {passed:.1f} {returned:.1f}")
        if named < len(types):
            continue
        # C calls CC30.
        module += f'export fn z{k}({", ".join(f"{t} {a}" for a, t in args)}) -> {ret} {{\n    unsafe {{\n'
        module += f'        printf("z{k} %.1f\\n", {total(args, "f64")});\n        var {ret} r = {zero(ret)};\n'
        module += assign("r", ret, result, " " * 8) + "        return r;\n    }\n}\n"
        header += f"void call{k}(void);\n"
        declared += f"extern fn call{k}() -> void;\n"
        c += f"extern {c_type(ret)} z{k}({c_params});\nvoid call{k}(void) {{\n" + "".join(f"  {c_type(t)} {a};\n" for a, t in args)
        c += "".join(assign(a, t, vs, "  ") for (a, t), vs in zip(args, values))
        c += f'  {c_type(ret)} r = z{k}({names});\n  printf("%.1f\\n", {total([("r", ret)], "double")});\n}}\n'
        main += f"        call{k}();\n"
        expected += [f"z{k} {passed:.1f}", f"{returned:.1f}"]
    module = (declared if own else 'import legacy "calls.h";\n') + module
    for name, text in (("calls.h", header), ("calls.c", c), ("main.c30", f"{module}fn main() {{\n    unsafe {{\n{main}    }}\n}}\n")):
        with open(os.path.join(directory, name), "w") as f:
            f.write(text)
    return expected
