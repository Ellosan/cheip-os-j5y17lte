/* Android's shared memory on a kernel without ashmem: memfd instead. Emulator only. */
static long sc(long n,long a,long b,long c){register long x8 asm("x8")=n,x0 asm("x0")=a,x1 asm("x1")=b,x2 asm("x2")=c;asm volatile("svc 0":"+r"(x0):"r"(x8),"r"(x1),"r"(x2):"memory");return x0;}
int ashmem_create_region(const char*n,unsigned long s){long f=sc(279,(long)(n?n:"ashmem"),1,0);if(f<0)return -1;if(sc(46,f,s,0)<0)return -1;return f;}
int ashmem_set_prot_region(int f,int p){return 0;}
int ashmem_pin_region(int f,unsigned long o,unsigned long l){return 0;}
int ashmem_unpin_region(int f,unsigned long o,unsigned long l){return 0;}
int ashmem_get_size_region(int f){long o=sc(62,f,0,2);sc(62,f,0,0);return o;}
int ashmem_valid(int f){return 1;}

/*
 * The emulated screen keeps its last picture when Linux turns it off, and SHRP
 * would look frozen. Paint it black first, as the real one goes dark.
 */
#define FBIOBLANK 0x4611
static char black[720 * 4];
int ioctl(int fd, int cmd, void *arg)
{
	long ret;

	if (cmd == FBIOBLANK && arg) {
		long wait[2] = {0, 150000000};

		for (int y = 0; y < 1280; y++) {
			register long x8 asm("x8") = 68, x0 asm("x0") = fd, x1 asm("x1") = (long)black,
				x2 asm("x2") = sizeof(black), x3 asm("x3") = (long)y * sizeof(black);
			asm volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory");
		}
		sc(101, (long)wait, 0, 0);
	}
	ret = sc(29, fd, cmd, (long)arg);
	if (ret < 0) {
		extern int *__errno(void);

		*__errno() = -ret;
		return -1;
	}
	return ret;
}

/*
 * Restart and power off: SHRP asks Android's init for them (sys.powerctl).
 * There is no such init here, so do what it does: write everything out, make
 * the file systems read-only, and tell the kernel, with the reason ("recovery",
 * "download") for the bootloader.
 */
static int starts(const char *s, const char *with)
{
	while (*with)
		if (*s++ != *with++)
			return 0;
	return 1;
}

int __system_property_set(const char *name, const char *value)
{
	long wait[2] = {0, 700000000}, f, cmd = 0x01234567;
	const char *why = 0;

	if (!name || !value || !starts(name, "sys.powerctl"))
		return -1;	/* nobody keeps Android's settings here */
	if (starts(value, "shutdown")) {
		cmd = 0x4321fedc;
	} else if (starts(value, "reboot,") && value[7]) {
		cmd = (int)0xa1b2c3d4;
		why = value + 7;
	}
	sc(81, 0, 0, 0);
	f = sc(56, -100, (long)"/proc/sysrq-trigger", 1);
	if (f >= 0)
		sc(64, f, (long)"u", 1);
	sc(101, (long)wait, 0, 0);
	{
		register long x8 asm("x8") = 142, x0 asm("x0") = (int)0xfee1dead, x1 asm("x1") = 672274793,
			x2 asm("x2") = cmd, x3 asm("x3") = (long)why;
		asm volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory");
	}
	return 0;
}
