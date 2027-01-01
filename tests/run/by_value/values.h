/* Structs of every shape that the calling convention treats differently. */
#include <stdint.h>
struct ints { int32_t a, b, c; };
struct three { uint8_t r, g, b; };
struct vec3 { float x, y, z; };
struct mixed { double d; int8_t k; };
struct big { int64_t v[4]; };
union word { float f; int32_t i; };

struct ints ints_add(struct ints s, int n);
struct three three_swap(struct three c);
struct vec3 vec3_scale(struct vec3 v, float by);
struct mixed mixed_neg(struct mixed m);
struct big big_add(struct big x, struct big y);
union word word_bits(union word w);
/* x has to go to the stack as a whole, while n still gets a register */
long crowded(long a, long b, long c, long d, long e, struct ints x, long n);
struct big apply(struct big (*f)(struct ints, struct big, double), struct ints i, struct big b);

/* What CC30 makes of `union Shape { Dot, Circle(f64), Box(i32, i32) }`. */
struct Shape { int tag; union { double radius; struct { int w, h; }; }; };
double area(struct Shape s);
/* Exported by main.c30 */
struct vec3 by_value_cross(struct vec3 a, struct vec3 b);
struct vec3 call_back(void);
