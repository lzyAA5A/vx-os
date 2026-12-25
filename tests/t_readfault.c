/* t_readfault.c - read from a virtual page that was never mapped. */
extern void con_write(char *s);
extern void con_writeint(int n);

int main()
{
    int *p;
    int v;
    con_write("reading an unmapped page (VA 0x3000)...\n");
    p = 12288;                     /* 0x3000: inside the heap range, unmapped */
    v = *p;
    con_write("BUG: read succeeded, value ");
    con_writeint(v);
    con_write("\n");
    return 1;
}
