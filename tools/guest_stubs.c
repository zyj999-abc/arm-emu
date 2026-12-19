/* guest_stubs.c — 波28：为 selftest_guest.py 提供 libcrypto 导入桩（freestanding）
 * 编译：clang --target=aarch64-linux-gnu -ffreestanding -fno-builtin -O1 -c
 * 只实现 boringssl_self_test64 KAT 路径会用到的 libc/内存函数。
 */
typedef unsigned long size_t;

static unsigned char heap[1 << 20];
static size_t hp;

void *memcpy(void *d, const void *s, size_t n) {
    unsigned char *D = d;
    const unsigned char *S = s;
    for (size_t i = 0; i < n; i++) D[i] = S[i];
    return d;
}
void *memmove(void *d, const void *s, size_t n) {
    unsigned char *D = d;
    const unsigned char *S = s;
    if (D < S) { for (size_t i = 0; i < n; i++) D[i] = S[i]; }
    else { for (size_t i = n; i > 0; i--) D[i - 1] = S[i - 1]; }
    return d;
}
void *memset(void *d, int c, size_t n) {
    unsigned char *D = d;
    for (size_t i = 0; i < n; i++) D[i] = (unsigned char)c;
    return d;
}
int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *A = a, *B = b;
    for (size_t i = 0; i < n; i++) if (A[i] != B[i]) return A[i] < B[i] ? -1 : 1;
    return 0;
}
void *memchr(const void *s, int c, size_t n) {
    const unsigned char *S = s;
    for (size_t i = 0; i < n; i++) if (S[i] == (unsigned char)c) return (void *)(S + i);
    return 0;
}
void *malloc(size_t n) {
    hp = (hp + 15) & ~(size_t)15;
    void *p = heap + hp;
    hp += n;
    return p;
}
void *calloc(size_t a, size_t b) {
    size_t n = a * b;
    void *p = malloc(n);
    memset(p, 0, n);
    return p;
}
void *realloc(void *p, size_t n) {
    if (!p) return malloc(n);
    void *q = malloc(n);
    memcpy(q, p, n);
    return q;
}
void free(void *p) { (void)p; }
size_t sdallocx(void *p, size_t n, int flags) { (void)p; (void)n; (void)flags; return 0; }
void *OPENSSL_memory_alloc(size_t n) { return malloc(n); }
void OPENSSL_memory_free(void *p) { free(p); }
size_t OPENSSL_memory_get_size(void *p) { (void)p; return 0; }

size_t strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
size_t __strlen_chk(const char *s, size_t n) { return strlen(s); }
int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}
int strncmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) return (unsigned char)a[i] - (unsigned char)b[i];
        if (!a[i]) return 0;
    }
    return 0;
}
char *strchr(const char *s, int c) {
    for (;; s++) { if (*s == (char)c) return (char *)s; if (!*s) return 0; }
}
char *strdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    memcpy(p, s, n);
    return p;
}
char *strerror(int e) { (void)e; return "stub"; }

long time(long *t) { if (t) *t = 0x1000; return 0x1000; }
unsigned long getauxval(unsigned long type) {
    /* AT_HWCAP(26)：AES|PMULL|SHA1|SHA2，接近 Android 真机/HWCAP */
    if (type == 26) return (1u<<3)|(1u<<4)|(1u<<5)|(1u<<6);
    if (type == 25) return 0;                    /* AT_HWCAP2 */
    return 0;
}
int *__errno(void) { static int e = 0; return &e; }
void __stack_chk_fail(void) {}
volatile unsigned long abort_lr;
void abort(void) { abort_lr = (unsigned long)__builtin_return_address(0); for (;;) {} }
void __cxa_finalize(void *p) { (void)p; }

/* ---- 其余导入的通用桩（KAT 路径多数不会走到） ---- */
static unsigned long long lcg = 0x12345678;
long syscall(long nr, long a, long b, long c, long d, long e, long f) {
    if (nr == 278) {                        /* getrandom */
        unsigned char *p = (unsigned char *)(unsigned long)a;
        for (long i = 0; i < b; i++) {
            lcg = lcg * 6364136223846793005ULL + 1442695040888963407ULL;
            p[i] = (unsigned char)(lcg >> 33);
        }
        return b;
    }
    if (nr == 64 || nr == 66) return 0;     /* write/writev：丢弃 */
    if (nr == 222) {                        /* mmap：简单线性分配 */
        static unsigned long base = 0x900000;
        long n = (b + 0xFFF) & ~0xFFFL;
        long r = (long)base;
        base += n;
        return r;
    }
    if (nr == 215) return 0;                /* munmap */
    return -1;
}
int getenv(const char *n) { (void)n; return 0; }
int __system_property_get(const char *n, char *v) { (void)n; if (v) v[0] = 0; return 0; }
long sysconf(int name) { if (name == 30) return 4096; return -1; }  /* _SC_PAGESIZE */
int getpagesize(void) { return 4096; }
int mprotect(void *p, size_t n, int f) { (void)p; (void)n; (void)f; return 0; }
int madvise(void *p, size_t n, int f) { (void)p; (void)n; (void)f; return 0; }
int close(int fd) { (void)fd; return 0; }
long read(int fd, void *b, size_t n) { (void)fd; (void)b; (void)n; return -1; }
long write(int fd, const void *b, size_t n) { (void)fd; (void)b; return (long)n; }
long lseek(int fd, long off, int wh) { (void)fd; (void)off; (void)wh; return -1; }
int fcntl(int fd, int cmd, long arg) { (void)fd; (void)cmd; (void)arg; return -1; }
int pthread_mutex_lock(void *m) { (void)m; return 0; }
int pthread_mutex_unlock(void *m) { (void)m; return 0; }
int pthread_rwlock_rdlock(void *m) { (void)m; return 0; }
int pthread_rwlock_wrlock(void *m) { (void)m; return 0; }
int pthread_rwlock_unlock(void *m) { (void)m; return 0; }
int pthread_rwlock_init(void *m, void *a) { (void)m; (void)a; return 0; }
int pthread_rwlock_destroy(void *m) { (void)m; return 0; }
int pthread_key_create(void *k, void *d) { (void)d; *(unsigned long *)k = 1; return 0; }
void *pthread_getspecific(unsigned long k) { (void)k; return 0; }
int pthread_setspecific(unsigned long k, void *v) { (void)k; (void)v; return 0; }
int pthread_once(void *o, void (*init)(void)) {
    static void *seen[32];
    static int n;
    for (int i = 0; i < n; i++) if (seen[i] == o) return 0;
    if (n < 32) seen[n++] = o;
    if (init) init();
    return 0;
}
int stat(const char *p, void *b) { (void)p; (void)b; return -1; }
void *stderr_dummy;
void *stderr = &stderr_dummy;
int sscanf(const char *s, const char *f, ...) { (void)s; (void)f; return 0; }
int vsnprintf(char *b, size_t n, const char *f, void *ap) { (void)f; (void)ap; if (n) b[0] = 0; return 0; }
int fprintf(void *fp, const char *f, ...) { (void)fp; (void)f; return 0; }
int fputc(int c, void *fp) { (void)c; (void)fp; return c; }
int fputs(const char *s, void *fp) { (void)s; (void)fp; return 0; }
void perror(const char *s) { (void)s; }
void *fopen(const char *p, const char *m) { (void)p; (void)m; return 0; }
int fclose(void *fp) { (void)fp; return 0; }
size_t fread(void *b, size_t s, size_t n, void *fp) { (void)b; (void)s; (void)n; (void)fp; return 0; }
size_t fwrite(const void *b, size_t s, size_t n, void *fp) { (void)b; (void)fp; return s * n; }
int fseek(void *fp, long o, int w) { (void)fp; (void)o; (void)w; return -1; }
long ftell(void *fp) { (void)fp; return 0; }
int feof(void *fp) { (void)fp; return 1; }
int ferror(void *fp) { (void)fp; return 0; }
int fflush(void *fp) { (void)fp; return 0; }
char *fgets(char *s, int n, void *fp) { (void)n; (void)fp; if (s) s[0] = 0; return s; }
void *bsearch(const void *k,const void *b,size_t n,size_t sz,int(*cmp)(const void*,const void*)){ (void)k;(void)b;(void)n;(void)sz;(void)cmp; return 0; }
void qsort(void *base, size_t n, size_t sz, void *cmp) { (void)base; (void)n; (void)sz; (void)cmp; }
