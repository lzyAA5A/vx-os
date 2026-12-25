/* t_ctrl.c - control flow, recursion, globals, arrays, strings, structs */
extern void con_write(char *s);
extern void con_writeint(int n);
extern void con_writehex(int n);
extern void con_writeln();
extern int str_len(char *s);

#define N 8
int fact(int n);
int g_sum;
int g_arr[N];

struct pt { int x; int y; };

int fact(int n)
{
    if (n <= 1) return 1;
    return n * fact(n - 1);
}

int fib(int n)
{
    if (n < 2) return n;
    return fib(n - 1) + fib(n - 2);
}

int main()
{
    int i;
    int j;
    char *msg;
    struct pt p;
    struct pt *pp;

    con_write("fact 6 = ");
    con_writeint(fact(6));
    con_writeln();

    con_write("fib 10 = ");
    con_writeint(fib(10));
    con_writeln();

    /* array + global */
    g_sum = 0;
    for (i = 0; i < N; i = i + 1) {
        g_arr[i] = i * i;
        g_sum = g_sum + g_arr[i];
    }
    con_write("sum of squares 0..7 = ");
    con_writeint(g_sum);
    con_writeln();

    /* while + break + continue */
    i = 0;
    j = 0;
    while (i < 10) {
        i = i + 1;
        if (i % 2 == 0) continue;
        if (i > 7) break;
        j = j + i;
    }
    con_write("odd sum 1..7 = ");
    con_writeint(j);
    con_writeln();

    /* logical operators */
    con_write("1 && 0 = ");
    con_writeint(1 && 0);
    con_write("  1 || 0 = ");
    con_writeint(1 || 0);
    con_write("  !0 = ");
    con_writeint(!0);
    con_writeln();

    /* comparison matrix */
    con_write("3<4 ");
    con_writeint(3 < 4);
    con_write(" 4<3 ");
    con_writeint(4 < 3);
    con_write(" 3==3 ");
    con_writeint(3 == 3);
    con_write(" 3!=3 ");
    con_writeint(3 != 3);
    con_write(" 5>=5 ");
    con_writeint(5 >= 5);
    con_writeln();

    /* strings and pointers */
    msg = "hello,pointer";
    con_write(msg);
    con_write(" len=");
    con_writeint(str_len(msg));
    con_writeln();

    /* struct through a pointer */
    pp = &p;
    pp->x = 11;
    pp->y = 31;
    con_write("pt = ");
    con_writeint(p.x);
    con_write(",");
    con_writeint(p.y);
    con_writeln();

    /* char arithmetic */
    p.x = 'A';
    con_write("char A+1 = ");
    con_writeint(p.x + 1);
    con_write(" hex 255 = 0x");
    con_writehex(255);
    con_writeln();

    con_write("t_ctrl done\n");
    return 0;
}
