/* s5_deep.c - parser stack stress: deep parenthesis nesting + deep call chain.
 * Kept under 1200 bytes so the device's CC (g_src[1200]) can compile it. */
int add1(int x) { return x + 1; }
int add2(int x) { return add1(add1(x)); }
int add3(int x) { return add2(add2(x)); }
int add4(int x) { return add3(add3(x)); }

int deep(int n)
{
    if (n <= 0) return 0;
    return n + deep(n - 1);
}

int main(void)
{
    int a, b, c, d, e, f;
    a = 1; b = 2; c = 3; d = 4; e = 5; f = 6;
    con_write("nest=");
    con_writeint(((((a + b) * (c + d)) - ((e + f) * (a + c))) +
                  (((b * c) + (d * e)) - ((f + a) * (b + d)))));
    con_write("\n");
    con_write("chain=");
    con_writeint(add4(add4(add4(add4(a)))));
    con_write("\n");
    con_write("rec=");
    con_writeint(deep(12));
    con_write("\n");
    return 0;
}
