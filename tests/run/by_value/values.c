#include "values.h"
struct ints ints_add(struct ints s, int n) { return (struct ints){s.a + n, s.b + n, s.c + n}; }
struct three three_swap(struct three c) { return (struct three){c.b, c.g, c.r}; }
struct vec3 vec3_scale(struct vec3 v, float by) { return (struct vec3){v.x * by, v.y * by, v.z * by}; }
struct mixed mixed_neg(struct mixed m) { return (struct mixed){-m.d, -m.k}; }
struct big big_add(struct big x, struct big y) {
  for (int i = 0; i < 4; i++) /* x is a copy: the caller's must not change */
    x.v[i] += y.v[i];
  return x;
}
struct Empty {};
int empty(struct Empty a, int n, struct Empty b) { return n; }
union word word_bits(union word w) { w.i++; return w; }
long crowded(long a, long b, long c, long d, long e, struct ints x, long n) {
  return a + b + c + d + e + x.a * 100 + x.b * 1000 + x.c * 10000 + n * 100000;
}
struct big apply(struct big (*f)(struct ints, struct big, double), struct ints i, struct big b) { return f(i, b, 0.5); }
double area(struct Shape s) { return s.tag == 0 ? 0 : s.tag == 1 ? 3 * s.radius * s.radius : s.w * s.h; }
struct vec3 call_back(void) { return by_value_cross((struct vec3){1, 0, 0}, (struct vec3){0, 1, 0}); }
