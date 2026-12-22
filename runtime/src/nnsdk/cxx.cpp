// La libc++ de Nintendo (std::__1) que importa el juego, salvo locale/iostreams/regex (cxx_ios.cpp). El layout es
// el de libc++ ABI v1, igual que en el NDK, pero se implementan a mano: la memoria de los strings tiene que salir del
// operator new del juego, que es quien la libera después. Se definen con su nombre mangleado porque std::__1 no
// existe en el NDK (usa std::__ndk1); lo que necesita vtable o typeinfo (shared_ptr) se declara como clase de verdad.
//
// Lo que está fuera de std::__1 (std::exception, logic_error, sus typeinfo/vtables, std::nothrow, __cxa_throw y
// compañía, _Unwind_*) no se puede definir aquí: la libc++abi/libunwind estática de libnnsdk ya define esos nombres
// (el enlazado daría "duplicate symbol") y --exclude-libs los oculta. Los tiene que dar el loader (host_symbols.c),
// que es la misma copia de libc++abi que ya le da al juego __cxa_begin_catch, la personality y las vtables de
// __cxxabiv1: el juego tiene que lanzar, capturar y comparar typeinfo con una sola copia.
//
// Las excepciones que en la Switch lanzaría la propia libc++ (out_of_range, length_error, stoul sin número…) aquí
// terminan el proceso con un mensaje: una excepción de nuestra copia no llegaría al juego (nuestra libunwind no ve sus
// FDE y él captura con la copia del loader), y el juego no tiene catch con tipo (sus 14 catch son catch (...), casi
// todos de limpiar y relanzar), así que en la consola acabaría igual en terminate.

#include <errno.h>
#include <pthread.h>
#include <time.h>

#include <algorithm>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <new>
#include <random>
#include <typeinfo>

#include "nnsdk/os.h"
#include "nnsdk/runtime.h"

using namespace nn;

namespace {

constexpr size_t kShortMax = 22;

// basic_string<char>: largo = {capacidad reservada | 1, tamaño, datos}; corto = {tamaño << 1, 23 bytes}.
struct String {
    union {
        struct {
            size_t cap;
            size_t size;
            char* data;
        } l;
        struct {
            unsigned char size;
            char data[23];
        } s;
    };
    bool is_long() const { return s.size & 1; }
    size_t length() const { return is_long() ? l.size : s.size >> 1; }
    const char* chars() const { return is_long() ? l.data : s.data; }
    char* chars() { return is_long() ? l.data : s.data; }
    // Caracteres que caben sin realojar (sin contar el 0 final).
    size_t capacity() const { return is_long() ? (l.cap & ~size_t{1}) - 1 : kShortMax; }
};
static_assert(sizeof(String) == 24);

// Escribe [p, p+n) en str. Si str ya tenía contenido (fresh = false) libera su buffer al final,
// por si p apunta dentro de él.
void set_chars(String* str, const char* p, size_t n, bool fresh) {
    char* old = !fresh && str->is_long() ? str->l.data : nullptr;
    if (old && (str->l.cap & ~size_t{1}) > n) {
        memmove(old, p, n);
        old[n] = 0;
        str->l.size = n;
        return;
    }
    if (n <= kShortMax) {
        char tmp[kShortMax + 1];
        memcpy(tmp, p, n);
        str->s.size = static_cast<unsigned char>(n << 1);
        memcpy(str->s.data, tmp, n);
        str->s.data[n] = 0;
    } else {
        size_t alloc = (n + 16) & ~size_t{15};
        auto* d = static_cast<char*>(nnsdk::host().game_new(alloc));
        memcpy(d, p, n);
        d[n] = 0;
        str->l.cap = alloc | 1;
        str->l.size = n;
        str->l.data = d;
    }
    if (old) nnsdk::host().game_delete(old);
}

// Fija el tamaño (y el 0 final) sin tocar el buffer.
void set_length(String* str, size_t n) {
    if (str->is_long())
        str->l.size = n;
    else
        str->s.size = static_cast<unsigned char>(n << 1);
    str->chars()[n] = 0;
}

// Pasa el contenido a un buffer del juego con sitio para n caracteres (redondeado a 16 como __recommend de libc++).
void grow(String* str, size_t n) {
    const size_t len = str->length(), alloc = (n + 16) & ~size_t{15};
    auto* d = static_cast<char*>(nnsdk::host().game_new(alloc));
    memcpy(d, str->chars(), len + 1);
    if (str->is_long()) nnsdk::host().game_delete(str->l.data);
    str->l.cap = alloc | 1;
    str->l.size = len;
    str->l.data = d;
}

// Sustituye [pos, pos+n_old) por [p, p+n). Si no cabe crece como __grow_by de libc++ (al menos al doble).
// p puede apuntar dentro del propio string (s.append(s.c_str())): entonces se copia antes de mover nada.
void replace_chars(String* str, size_t pos, size_t n_old, const char* p, size_t n) {
    const char* cur = str->chars();
    const size_t len = str->length();
    if (n && p >= cur && p <= cur + len) {
        char tmp[256];
        char* copy = n <= sizeof tmp ? tmp : static_cast<char*>(malloc(n));
        memcpy(copy, p, n);
        replace_chars(str, pos, n_old, copy, n);
        if (copy != tmp) free(copy);
        return;
    }
    const size_t total = len - n_old + n, cap = str->capacity();
    if (total > cap) grow(str, std::max(total, 2 * cap));
    char* d = str->chars();
    memmove(d + pos + n, d + pos + n_old, len - pos - n_old);
    if (n) memcpy(d + pos, p, n);
    set_length(str, total);
}

// basic_string<wchar_t> (wchar_t de 4 bytes): corto = {tamaño << 1, relleno, 5 wchar_t desde +4}; largo como el de char,
// con la capacidad en elementos.
struct WString {
    union {
        struct {
            size_t cap;
            size_t size;
            wchar_t* data;
        } l;
        struct {
            unsigned char size;
            wchar_t data[5];
        } s;
    };
};
static_assert(sizeof(WString) == 24 && offsetof(WString, s.data) == 4);

[[noreturn]] void fail(const char* what) {
    printf("[libc++] %s\n", what);
    fflush(stdout);
    abort();
}

int64_t clock_ns(clockid_t clock) {
    timespec ts;
    clock_gettime(clock, &ts);
    return ts.tv_sec * 1'000'000'000LL + ts.tv_nsec;
}

// unique_lock<mutex> = {mutex*, bool}: el mutex es el primer campo.
os::MutexType* lock_mutex(void* unique_lock) { return *static_cast<os::MutexType**>(unique_lock); }

String from_number(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
String from_number(const char* fmt, ...) {
    char buf[32];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    String r{};
    set_chars(&r, buf, static_cast<size_t>(n), true);
    return r;
}

// call_once: un mutex y una condición para todas las once_flag, como libc++.
pthread_mutex_t g_once_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t g_once_cond = PTHREAD_COND_INITIALIZER;

// Los 16 mutex de los shared_ptr atómicos (atomic_load(&sp)…). __sp_mut es opaco para el juego: solo recibe la
// referencia y llama lock/unlock, así que aquí el __sp_mut es directamente el pthread_mutex_t (a cero = el
// PTHREAD_MUTEX_INITIALIZER de bionic).
pthread_mutex_t g_sp_mutex[16] = {};

// El mt19937 de la libc++ de Nintendo: sus palabras son uint_fast32_t = 32 bits en musl (en bionic son 64, por eso
// no vale std::mt19937 del NDK).
using Mt19937 = std::mersenne_twister_engine<uint32_t, 32, 624, 397, 31, 0x9908b0df, 11, 0xffffffff, 7, 0x9d2c5680,
                                             15, 0xefc60000, 18, 1812433253>;
static_assert(sizeof(Mt19937) == 0x9c8);

}  // namespace

extern "C" {

// basic_string(const basic_string&)
void _ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEC1ERKS5_(String* self, const String* other) {
    set_chars(self, other->chars(), other->length(), true);
}

// basic_string(const basic_string& str, size_type pos, size_type n, const allocator&): substr.
void _ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEC1ERKS5_mmRKS4_(String* self, const String* str,
                                                                                    size_t pos, size_t n, const void*) {
    const size_t len = str->length();
    if (pos > len) fail("basic_string(str, pos, n): out_of_range");
    set_chars(self, str->chars() + pos, std::min(n, len - pos), true);
}

// basic_string& operator=(const basic_string&)
String* _ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEaSERKS5_(String* self, const String* other) {
    if (self != other) set_chars(self, other->chars(), other->length(), false);
    return self;
}

// basic_string& operator=(char)
String* _ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEaSEc(String* self, char c) {
    set_chars(self, &c, 1, false);
    return self;
}

// basic_string& assign(const char*)
String* _ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6assignEPKc(String* self, const char* s) {
    set_chars(self, s, strlen(s), false);
    return self;
}
// basic_string& assign(const char*, size_type)
String* _ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6assignEPKcm(String* self, const char* s,
                                                                                   size_t n) {
    set_chars(self, s, n, false);
    return self;
}

// basic_string& append(const char*) / append(const char*, size_type)
String* _ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6appendEPKcm(String* self, const char* s,
                                                                                   size_t n) {
    replace_chars(self, self->length(), 0, s, n);
    return self;
}
String* _ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6appendEPKc(String* self, const char* s) {
    replace_chars(self, self->length(), 0, s, strlen(s));
    return self;
}

// basic_string& insert(size_type pos, const char*)
String* _ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6insertEmPKc(String* self, size_t pos,
                                                                                   const char* s) {
    if (pos > self->length()) fail("basic_string::insert: out_of_range");
    replace_chars(self, pos, 0, s, strlen(s));
    return self;
}

void _ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE9push_backEc(String* self, char c) {
    replace_chars(self, self->length(), 0, &c, 1);
}

// reference at(size_type pos)
char* _ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE2atEm(String* self, size_t pos) {
    if (pos >= self->length()) fail("basic_string::at: out_of_range");
    return self->chars() + pos;
}

// basic_string& assign(const basic_string& str, size_type pos, size_type n)
String* _ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6assignERKS5_mm(String* self, const String* str,
                                                                                      size_t pos, size_t n) {
    const size_t len = str->length();
    if (pos > len) fail("basic_string::assign: out_of_range");
    set_chars(self, str->chars() + pos, std::min(n, len - pos), false);
    return self;
}

// basic_string& replace(size_type pos, size_type n, const char* s)
String* _ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE7replaceEmmPKc(String* self, size_t pos, size_t n,
                                                                                     const char* s) {
    const size_t len = self->length();
    if (pos > len) fail("basic_string::replace: out_of_range");
    replace_chars(self, pos, std::min(n, len - pos), s, strlen(s));
    return self;
}

// ~basic_string()
void _ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEED2Ev(String* self) {
    if (self->is_long()) nnsdk::host().game_delete(self->l.data);
}

// void reserve(size_type n): solo crece (libc++ también encoge, pero no hace falta).
void _ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE7reserveEm(String* self, size_t n) {
    if (n >= 0x7ffffffffffffff0) fail("basic_string::reserve: length_error");
    if (n > self->capacity()) grow(self, n);
}

// basic_string& append(size_type n, char c)
String* _ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6appendEmc(String* self, size_t n, char c) {
    const size_t len = self->length(), cap = self->capacity();
    if (len + n > cap) grow(self, std::max(len + n, 2 * cap));
    memset(self->chars() + len, c, n);
    set_length(self, len + n);
    return self;
}

// void resize(size_type n, char c)
void _ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6resizeEmc(String* self, size_t n, char c) {
    const size_t len = self->length();
    if (n <= len)
        set_length(self, n);
    else
        _ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6appendEmc(self, n - len, c);
}

// basic_string& erase(size_type pos, size_type n)
String* _ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE5eraseEmm(String* self, size_t pos, size_t n) {
    const size_t len = self->length();
    if (pos > len) fail("basic_string::erase: out_of_range");
    replace_chars(self, pos, std::min(n, len - pos), nullptr, 0);
    return self;
}

// El crecimiento de libc++ que el código en línea del juego llama antes de escribir: deja sitio para
// old_cap + delta_cap, copia los n_copy primeros, salta n_del y deja n_add libres antes del resto. No toca el tamaño.
void _ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE9__grow_byEmmmmmm(String* self, size_t old_cap,
                                                                                    size_t delta_cap, size_t old_sz,
                                                                                    size_t n_copy, size_t n_del,
                                                                                    size_t n_add) {
    const size_t want = std::max(old_cap + delta_cap, 2 * old_cap);
    const size_t alloc = (std::max(want, kShortMax + 1) + 16) & ~size_t{15};
    char* old = self->chars();
    auto* d = static_cast<char*>(nnsdk::host().game_new(alloc));
    if (n_copy) memcpy(d, old, n_copy);
    const size_t rest = old_sz - n_del - n_copy;
    if (rest) memcpy(d + n_copy + n_add, old + n_copy + n_del, rest);
    if (self->is_long()) nnsdk::host().game_delete(old);
    self->l.cap = alloc | 1;
    self->l.data = d;
}

// size_type find(char c, size_type pos) const
size_t _ZNKSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE4findEcm(const String* self, char c,
                                                                               size_t pos) {
    const size_t len = self->length();
    if (pos >= len) return ~size_t{0};
    const void* hit = memchr(self->chars() + pos, c, len - pos);
    return hit ? static_cast<const char*>(hit) - self->chars() : ~size_t{0};
}

// size_type rfind(char c, size_type pos) const
size_t _ZNKSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE5rfindEcm(const String* self, char c,
                                                                                size_t pos) {
    const size_t len = self->length();
    if (!len) return ~size_t{0};
    for (size_t k = std::min(pos, len - 1) + 1; k-- > 0;)
        if (self->chars()[k] == c) return k;
    return ~size_t{0};
}

// size_type rfind(const char* s, size_type pos, size_type n) const
size_t _ZNKSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE5rfindEPKcmm(const String* self, const char* s,
                                                                                   size_t pos, size_t n) {
    const size_t len = self->length();
    if (n > len) return ~size_t{0};
    for (size_t k = std::min(pos, len - n) + 1; k-- > 0;)
        if (memcmp(self->chars() + k, s, n) == 0) return k;
    return ~size_t{0};
}

// int compare(size_type pos, size_type n1, const char* s, size_type n2) const
int _ZNKSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE7compareEmmPKcm(const String* self, size_t pos,
                                                                                    size_t n1, const char* s,
                                                                                    size_t n2) {
    size_t size = self->length();
    if (pos > size) fail("basic_string::compare: out_of_range");
    size_t len = n1 < size - pos ? n1 : size - pos;
    int r = memcmp(self->chars() + pos, s, len < n2 ? len : n2);
    if (r) return r;
    return len < n2 ? -1 : len > n2 ? 1 : 0;
}

// int compare(const char*) const
int _ZNKSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE7compareEPKc(const String* self, const char* s) {
    return _ZNKSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE7compareEmmPKcm(self, 0, SIZE_MAX, s,
                                                                                           strlen(s));
}

// operator+(const char*, const string&)
String _ZNSt3__1plIcNS_11char_traitsIcEENS_9allocatorIcEEEENS_12basic_stringIT_T0_T1_EEPKS6_RKS9_(const char* lhs,
                                                                                                 const String* rhs) {
    String r{};
    set_chars(&r, lhs, strlen(lhs), true);
    replace_chars(&r, r.length(), 0, rhs->chars(), rhs->length());
    return r;
}

// wstring: __init(size_type n, wchar_t c) = n copias de c (wstring(n, c)).
void _ZNSt3__112basic_stringIwNS_11char_traitsIwEENS_9allocatorIwEEE6__initEmw(WString* self, size_t n, wchar_t c) {
    if (n >= 0x3ffffffffffffff0) fail("wstring: length_error");
    wchar_t* d;
    if (n < 5) {
        self->s.size = static_cast<unsigned char>(n << 1);
        d = self->s.data;
    } else {
        const size_t count = (n + 4) & ~size_t{3};  // __recommend(n) + 1: múltiplo de 16 bytes
        d = static_cast<wchar_t*>(nnsdk::host().game_new(count * sizeof(wchar_t)));
        self->l.cap = count | 1;
        self->l.size = n;
        self->l.data = d;
    }
    for (size_t k = 0; k < n; k++) d[k] = c;
    d[n] = 0;
}

void _ZNKSt3__121__basic_string_commonILb1EE20__throw_length_errorEv() { fail("basic_string: length_error"); }
void _ZNKSt3__121__basic_string_commonILb1EE20__throw_out_of_rangeEv() { fail("basic_string: out_of_range"); }
void _ZNKSt3__120__vector_base_commonILb1EE20__throw_length_errorEv() { fail("vector: length_error"); }
void _ZNKSt3__120__vector_base_commonILb1EE20__throw_out_of_rangeEv() { fail("vector: out_of_range"); }
// std::system_error (mutex/thread que fallan en libc++): en la consola acabaría en terminate igual.
void _ZNSt3__120__throw_system_errorEiPKc(int ev, const char* what) {
    printf("[libc++] system_error %d: %s\n", ev, what ? what : "");
    fail("system_error");
}

// to_string: printf en la locale "C", como libc++.
String _ZNSt3__19to_stringEi(int v) { return from_number("%d", v); }
String _ZNSt3__19to_stringEf(float v) { return from_number("%f", static_cast<double>(v)); }
String _ZNSt3__19to_stringEj(unsigned v) { return from_number("%u", v); }
String _ZNSt3__19to_stringEl(long v) { return from_number("%ld", v); }
String _ZNSt3__19to_stringEm(unsigned long v) { return from_number("%lu", v); }

// unsigned long stoul(const string&, size_t* idx, int base): strtoul conservando el errno del juego.
unsigned long _ZNSt3__15stoulERKNS_12basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEEPmi(const String* str,
                                                                                              size_t* idx, int base) {
    const char* p = str->chars();
    char* end;
    int saved = errno;
    errno = 0;
    unsigned long r = strtoul(p, &end, base);
    std::swap(errno, saved);
    if (saved == ERANGE) fail("stoul: out of range");
    if (end == p) fail("stoul: no conversion");
    if (idx) *idx = static_cast<size_t>(end - p);
    return r;
}

// Primo >= n, para el número de cubetas de unordered_map.
size_t _ZNSt3__112__next_primeEm(size_t n) {
    if (n <= 2) return 2;
    for (n |= 1;; n += 2) {
        bool prime = true;
        for (size_t d = 3; d * d <= n && prime; d += 2) prime = n % d != 0;
        if (prime) return n;
    }
}

// std::sort de enteros (las instancias que la libc++ trae compiladas: int en MH Rise, el resto en Xenoblade).
void _ZNSt3__16__sortIRNS_6__lessIiiEEPiEEvT0_S5_T_(int* first, int* last, void*) { std::sort(first, last); }
void _ZNSt3__16__sortIRNS_6__lessIhhEEPhEEvT0_S5_T_(uint8_t* first, uint8_t* last, void*) { std::sort(first, last); }
void _ZNSt3__16__sortIRNS_6__lessIttEEPtEEvT0_S5_T_(uint16_t* first, uint16_t* last, void*) { std::sort(first, last); }
void _ZNSt3__16__sortIRNS_6__lessIjjEEPjEEvT0_S5_T_(uint32_t* first, uint32_t* last, void*) { std::sort(first, last); }
void _ZNSt3__16__sortIRNS_6__lessImmEEPmEEvT0_S5_T_(uint64_t* first, uint64_t* last, void*) { std::sort(first, last); }
void _ZNSt3__16__sortIRNS_6__lessIyyEEPyEEvT0_S5_T_(unsigned long long* first, unsigned long long* last, void*) {
    std::sort(first, last);
}

// random_shuffle's generator (God Eater 3): __rs_get locks a mutex and hands out an object whose operator() draws from
// one shared mt19937 (Nintendo's: 32-bit words); its destructor unlocks. The object itself holds nothing.
static pthread_mutex_t g_rs_mutex = PTHREAD_MUTEX_INITIALIZER;
static Mt19937 g_rs_engine;  // (default seed, as libc++)
// Not trivially destructible, as libc++'s: returned through x8 like the game expects
struct RsDefault {
    ~RsDefault() {}
};
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type-c-linkage"
RsDefault _ZNSt3__18__rs_getEv() {
    pthread_mutex_lock(&g_rs_mutex);
    return RsDefault{};
}
#pragma clang diagnostic pop
void _ZNSt3__112__rs_defaultD1Ev(RsDefault*) { pthread_mutex_unlock(&g_rs_mutex); }
uint32_t _ZNSt3__112__rs_defaultclEv(RsDefault*) { return g_rs_engine(); }

// std::align(alignment, size, ptr, space): como libc++, nullptr y nada cambia si no cabe.
void* _ZNSt3__15alignEmmRPvRm(size_t alignment, size_t size, void** ptr, size_t* space) {
    const auto p = reinterpret_cast<uintptr_t>(*ptr);
    const uintptr_t aligned = (p + alignment - 1) & ~(alignment - 1);
    const size_t pad = aligned - p;
    if (size > *space || pad > *space - size) return nullptr;
    *space -= pad;
    *ptr = reinterpret_cast<void*>(aligned);
    return *ptr;
}

// ¿La llamada viene de esta librería? Los dos operadores de abajo no están en std::__1: tienen el mismo nombre que los
// de la libc++ del NDK enlazada aquí dentro, y al exportarlos para el juego también se los queda nuestro propio código.
// std::stable_sort pide su búfer temporal con new(nothrow) y lo suelta con el operator delete de la libc++ (free): con
// más de 128 elementos el búfer salía de la memoria del juego y free abortaba ("Scudo ERROR: corrupted chunk header").
// Pasó en el primer combate de Final Fantasy Resonance, al traducir un shader con 129 lecturas de textura o más
// (TexturePass ordena sus instrucciones con stable_sort); lo mismo en el validador de SPIRV-Tools y en lsfg/dll.cpp.
extern "C" {
extern const char __ehdr_start[] __attribute__((visibility("hidden")));  // los pone el enlazador: principio y final
extern const char _end[] __attribute__((visibility("hidden")));          // de libnnsdk.so en memoria
}
static inline bool from_runtime(const void* caller) {
    const auto pc = reinterpret_cast<uintptr_t>(caller);
    return pc >= reinterpret_cast<uintptr_t>(__ehdr_start) && pc < reinterpret_cast<uintptr_t>(_end);
}
// operator new(size_t, const nothrow_t&): con el operator new del juego, para que su delete lo libere. Desde nuestro
// código, malloc: es lo que libera el operator delete de la libc++ de aquí.
__attribute__((noinline)) void* _ZnwmRKSt9nothrow_t(size_t size, const void*) {
    if (from_runtime(__builtin_return_address(0))) {
        static int logged = 0;  // sin cerrojo: como mucho sale alguna línea de más
        if (logged < 3 && ++logged)
            printf("[nnsdk] new(nothrow) de libnnsdk: %zu bytes con malloc (búfer temporal de un stable_sort)\n", size);
        return malloc(size ? size : 1);
    }
    return nnsdk::host().game_new(size);
}
// operator delete(void*, align_val_t): el new alineado del juego va a su aligned_alloc (main lo exporta junto a
// malloc/free), así que se libera con su free. Desde nuestro código, el new alineado es el de la libc++ (posix_memalign).
// Freed by who owns the memory, not by who calls: a delete at the end of one of our functions is a tail call, so its
// return address is the game's (nn::fs::CloseFile's `delete f` freed our File with the game's free).
__attribute__((noinline)) void _ZdlPvSt11align_val_t(void* p, size_t) {
    if (!p) return;
    if (nnsdk::in_game_memory(p)) return nnsdk::host().game_free(p);
    free(p);
}

// operator new/delete y sus variantes de array: GOD EATER 3 (como Persona 5 Royal) los importa del SDK: main no
// los exporta, pero su malloc/free sí son suyos (el operator new del SDK llama a ese malloc). Así el juego reserva
// con su allocator, y nuestro propio código (la libc++ estática de aquí también acaba en estos nombres) con malloc,
// que es lo que libera el operator delete de aquí. Los juegos que exportan los suyos (MH Rise, MH Stories 2) siguen
// usando los de main: el loader resuelve primero contra main.
// new by caller (memory from our own code stays out of the game's heap; a tail-called new that lands in the game's
// heap does no harm), delete by owner (see _ZdlPvSt11align_val_t).
static void* new_from(const void* caller, size_t size) {
    if (from_runtime(caller)) {
        void* p = malloc(size ? size : 1);
        if (!p) throw std::bad_alloc();
        return p;
    }
    void* p = nnsdk::host().game_malloc(size ? size : 1);
    if (!p) throw std::bad_alloc();
    return p;
}
static void delete_from(void* p) {
    if (!p) return;
    if (nnsdk::in_game_memory(p)) return nnsdk::host().game_delete(p);
    free(p);
}
extern "C" {
__attribute__((noinline)) void* _Znwm(size_t size) { return new_from(__builtin_return_address(0), size); }
__attribute__((noinline)) void* _Znam(size_t size) { return new_from(__builtin_return_address(0), size); }
__attribute__((noinline)) void _ZdlPv(void* p) { delete_from(p); }
__attribute__((noinline)) void _ZdaPv(void* p) { delete_from(p); }
}

// chrono: steady_clock en nanosegundos, system_clock en microsegundos (libc++).
int64_t _ZNSt3__16chrono12steady_clock3nowEv() { return clock_ns(CLOCK_MONOTONIC); }
int64_t _ZNSt3__16chrono12system_clock3nowEv() { return clock_ns(CLOCK_REALTIME) / 1000; }
int64_t _ZNSt3__16chrono12system_clock11from_time_tEl(long t) { return t * 1'000'000; }

// this_thread::sleep_for(const nanoseconds&)
void _ZNSt3__111this_thread9sleep_forERKNS_6chrono8durationIxNS_5ratioILl1ELl1000000000EEEEE(const int64_t* ns) {
    if (*ns <= 0) return;
    timespec ts{static_cast<time_t>(*ns / 1'000'000'000), static_cast<long>(*ns % 1'000'000'000)};
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
    }
}

// this_thread::get_id(): basta con que sea distinto de 0 y único por hilo vivo (el juego no crea std::thread).
pthread_t _ZNSt3__130__libcpp_thread_get_current_idEv() { return pthread_self(); }
// std::__1::__libcpp_verbose_abort(const char*, ...): lo que llama la libc++ del juego cuando falla una de sus
// comprobaciones internas. Escribe el motivo y aborta, como la de la consola.
[[noreturn]] void _ZNSt3__122__libcpp_verbose_abortEPKcz(const char* format, ...) {
    va_list args;
    va_start(args, format);
    printf("[libc++] abort: ");
    vprintf(format, args);
    va_end(args);
    printf("\n");
    fflush(stdout);
    abort();
}

// call_once: el juego mira en línea si la flag ya es ~0 (hecho) y solo llama aquí si no; 1 = otro hilo la está
// ejecutando. La función corre sin el mutex, como en libc++. Si lanza, la excepción (del juego) atraviesa este
// marco y la flag se queda en 1, donde libc++ la volvería a 0: no hay catch aquí para que la unwind de la copia del
// loader no tenga que pasar por la personality de la nuestra.
void _ZNSt3__111__call_onceERVmPvPFvS2_E(volatile unsigned long* flag, void* arg, void (*func)(void*)) {
    pthread_mutex_lock(&g_once_mutex);
    while (*flag == 1) pthread_cond_wait(&g_once_cond, &g_once_mutex);
    if (*flag != 0) {
        pthread_mutex_unlock(&g_once_mutex);
        return;
    }
    *flag = 1;
    pthread_mutex_unlock(&g_once_mutex);
    func(arg);
    pthread_mutex_lock(&g_once_mutex);
    __atomic_store_n(flag, ~0ul, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_once_mutex);
    pthread_cond_broadcast(&g_once_cond);
}

// __sp_mut& __get_sp_mut(const void*) y __sp_mut::lock()/unlock().
pthread_mutex_t* _ZNSt3__112__get_sp_mutEPKv(const void* p) {
    return &g_sp_mutex[(reinterpret_cast<uintptr_t>(p) >> 4) % 16];
}
void _ZNSt3__18__sp_mut4lockEv(pthread_mutex_t* m) { pthread_mutex_lock(m); }
void _ZNSt3__18__sp_mut6unlockEv(pthread_mutex_t* m) { pthread_mutex_unlock(m); }

// random_device. GOD EATER 3's libc++ (Switch) kept a whole mt19937 in the object (0x9c8 bytes the game reserved);
// Persona 3 Reload's (Switch 2) keeps nothing in it: the game makes one in a byte of its stack (main+0x5383754, a
// 0x30-byte frame) and only calls operator() to seed nn::npln's random numbers. So the object is never written (doing
// it smashed the stack and the game died in its constructors) and each call is a number from the system's generator.
void _ZNSt3__113random_deviceC1ERKNS_12basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEE(void*, const String*) {}
void _ZNSt3__113random_deviceC2ERKNS_12basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEE(void*, const String*) {}
void _ZNSt3__113random_deviceD1Ev(void*) {}
void _ZNSt3__113random_deviceD2Ev(void*) {}
unsigned _ZNSt3__113random_deviceclEv(void*) { return arc4random(); }

// std::mutex y std::condition_variable: por dirección, sobre los de nn::os.
void _ZNSt3__15mutex4lockEv(os::MutexType* m) { os::LockMutex(m); }
void _ZNSt3__15mutex6unlockEv(os::MutexType* m) { os::UnlockMutex(m); }
void _ZNSt3__15mutexD1Ev(os::MutexType* m) { os::FinalizeMutex(m); }
bool _ZNSt3__15mutex8try_lockEv(os::MutexType* m) { return os::TryLockMutex(m); }

void _ZNSt3__118condition_variable10notify_oneEv(os::ConditionVariableType* c) { os::SignalConditionVariable(c); }
void _ZNSt3__118condition_variable10notify_allEv(os::ConditionVariableType* c) { os::BroadcastConditionVariable(c); }
void _ZNSt3__118condition_variableD1Ev(os::ConditionVariableType* c) { os::FinalizeConditionVariable(c); }
void _ZNSt3__118condition_variable4waitERNS_11unique_lockINS_5mutexEEE(os::ConditionVariableType* c, void* lock) {
    os::WaitConditionVariable(c, lock_mutex(lock));
}
// __do_timed_wait(unique_lock&, time_point<system_clock, nanoseconds>): plazo absoluto en ns.
void _ZNSt3__118condition_variable15__do_timed_waitERNS_11unique_lockINS_5mutexEEENS_6chrono10time_pointINS5_12system_clockENS5_8durationIxNS_5ratioILl1ELl1000000000EEEEEEE(
    os::ConditionVariableType* c, void* lock, int64_t deadline_ns) {
    int64_t left = deadline_ns - clock_ns(CLOCK_REALTIME);
    os::TimedWaitConditionVariable(c, lock_mutex(lock), TimeSpan{left > 0 ? left : 0});
}

// std::sort<float*, less<float>> de la libc++ del SDK de la consola (Xenoblade 3 la importa sin instanciarla).
void _ZNSt3__16__sortIRNS_6__lessIffEEPfEEvT0_S5_T_(float* first, float* last, void*) { std::sort(first, last); }

}  // extern "C"

// shared_ptr: el bloque de control lo instancia el juego (__shared_ptr_pointer<…>, __shared_ptr_emplace<…>) y sube y
// baja sus cuentas en línea con atómicos; aquí va la parte fuera de línea y la typeinfo de la base, con los mismos
// campos y el mismo orden de virtuales que libc++ (__release_weak llama __on_zero_shared_weak, slot 4).
namespace std {
namespace __1 {

class __shared_count {
  protected:
    long __shared_owners_;
    virtual ~__shared_count();

  private:
    virtual void __on_zero_shared() noexcept = 0;

  public:
    // Los D0 liberan objetos del juego.
    static void operator delete(void* p) noexcept { nnsdk::host().game_delete(p); }
};

class __shared_weak_count : private __shared_count {
    long __shared_weak_owners_;

  protected:
    ~__shared_weak_count() override;

  public:
    void __release_weak() noexcept;
    __shared_weak_count* lock() noexcept;
    virtual const void* __get_deleter(const type_info&) const noexcept;

  private:
    virtual void __on_zero_shared_weak() noexcept = 0;
};
static_assert(sizeof(__shared_weak_count) == 24);

__shared_count::~__shared_count() {}
__shared_weak_count::~__shared_weak_count() {}

// Como libc++: si no queda ningún weak_ptr (0) no hace falta el atómico, nadie más lo ve.
void __shared_weak_count::__release_weak() noexcept {
    if (__atomic_load_n(&__shared_weak_owners_, __ATOMIC_ACQUIRE) == 0 ||
        __atomic_add_fetch(&__shared_weak_owners_, -1, __ATOMIC_ACQ_REL) == -1)
        __on_zero_shared_weak();
}

// weak_ptr::lock(): sube la cuenta fuerte salvo que ya haya llegado a -1 (objeto destruido).
__shared_weak_count* __shared_weak_count::lock() noexcept {
    long owners = __atomic_load_n(&__shared_owners_, __ATOMIC_SEQ_CST);
    while (owners != -1)
        if (__atomic_compare_exchange_n(&__shared_owners_, &owners, owners + 1, true, __ATOMIC_SEQ_CST,
                                        __ATOMIC_SEQ_CST))
            return this;
    return nullptr;
}

// La base no tiene deleter; lo sobrescribe __shared_ptr_pointer en el juego.
const void* __shared_weak_count::__get_deleter(const type_info&) const noexcept { return nullptr; }

// bad_weak_ptr: lo lanza el juego en línea (shared_ptr(weak_ptr) caducado) con __cxa_throw y esta typeinfo/vtable;
// what() lo usa el terminate de la libc++abi.
class bad_weak_ptr : public exception {
  public:
    ~bad_weak_ptr() noexcept override;
    const char* what() const noexcept override;
    static void operator delete(void* p) noexcept { nnsdk::host().game_delete(p); }
};

bad_weak_ptr::~bad_weak_ptr() noexcept {}
const char* bad_weak_ptr::what() const noexcept { return "bad_weak_ptr"; }

}  // namespace __1
}  // namespace std
