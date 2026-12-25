/* t_fault.c - a task that tries to do what the MMU must stop.
 * Expected: the kernel kills THIS task with a protection fault report and
 * keeps running - the shell prompt comes back. */
extern void con_write(char *s);

int main()
{
    char *p;
    con_write("trying to write into the code page (VA 0x0000)...\n");
    p = 0;
    *p = 65;                       /* code pages are R+X: this must fault */
    con_write("BUG: the write went through!\n");
    return 1;
}
