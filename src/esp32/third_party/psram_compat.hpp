/*
 * psram_compat.hpp — лёгкий слой совместимости ESP-IDF / host для вендорных
 * декодеров Ogg Opus и Ogg Vorbis (без Arduino.h и без зависимостей на 2.5k
 * строк psram_unique_ptr.hpp).
 *
 * КРИТИЧНО: на ESP32-S3 все выделения (ps_malloc/ps_calloc/ps_realloc/ps_ptr)
 * идут СТРОГО в Octal PSRAM (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) — без
 * фолбэка во внутреннюю SRAM, чтобы сохранить запас INTERNAL >= 60 КБ /
 * DMA >= 55 КБ под I2S DMA и будущий ST7789 + LVGL 60 FPS.
 */
#pragma once

#include <algorithm>
#include <cassert>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

#ifdef ESP_PLATFORM
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#else
#ifndef EXT_RAM_BSS_ATTR
#define EXT_RAM_BSS_ATTR
#endif
#endif

#ifndef PROGMEM
#define PROGMEM
#endif

#ifndef IRAM_ATTR
#define IRAM_ATTR
#endif

#ifdef OMNIA_PSRAM_TEST_HOOK
extern "C" {
void *omnia_test_psram_malloc(size_t size);
void *omnia_test_psram_calloc(size_t count, size_t size);
void *omnia_test_psram_realloc(void *ptr, size_t size);
void  omnia_test_psram_free(void *ptr);
}
#endif

static inline bool psramFound()
{
    return true;
}

static inline void *ps_malloc(size_t size)
{
    if (size == 0U) size = 1U;
#ifdef OMNIA_PSRAM_TEST_HOOK
    return omnia_test_psram_malloc(size);
#elif defined(ESP_PLATFORM)
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    return std::malloc(size);
#endif
}

static inline void *ps_calloc(size_t count, size_t size)
{
    if (count == 0U || size == 0U) {
        count = 1U;
        size = 1U;
    }
#ifdef OMNIA_PSRAM_TEST_HOOK
    return omnia_test_psram_calloc(count, size);
#elif defined(ESP_PLATFORM)
    return heap_caps_calloc(count, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    return std::calloc(count, size);
#endif
}

static inline void *ps_realloc(void *ptr, size_t size)
{
    if (size == 0U) {
#ifdef OMNIA_PSRAM_TEST_HOOK
        omnia_test_psram_free(ptr);
#elif defined(ESP_PLATFORM)
        heap_caps_free(ptr);
#else
        std::free(ptr);
#endif
        return nullptr;
    }
#ifdef OMNIA_PSRAM_TEST_HOOK
    return omnia_test_psram_realloc(ptr, size);
#elif defined(ESP_PLATFORM)
    return heap_caps_realloc(ptr, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    return std::realloc(ptr, size);
#endif
}

static inline void ps_free(void *ptr)
{
    if (!ptr) return;
#ifdef OMNIA_PSRAM_TEST_HOOK
    omnia_test_psram_free(ptr);
#elif defined(ESP_PLATFORM)
    heap_caps_free(ptr);
#else
    std::free(ptr);
#endif
}

#ifdef ESP_PLATFORM
#ifndef log_e
#define log_e(fmt, ...) ESP_LOGE("omnia_codec", fmt, ##__VA_ARGS__)
#endif
#ifndef log_w
#define log_w(fmt, ...) ESP_LOGW("omnia_codec", fmt, ##__VA_ARGS__)
#endif
#ifndef log_i
#define log_i(fmt, ...) ESP_LOGI("omnia_codec", fmt, ##__VA_ARGS__)
#endif
#ifndef log_d
#define log_d(fmt, ...) ESP_LOGD("omnia_codec", fmt, ##__VA_ARGS__)
#endif
#ifndef log_v
#define log_v(fmt, ...) ESP_LOGV("omnia_codec", fmt, ##__VA_ARGS__)
#endif
#else
#ifndef log_e
#define log_e(fmt, ...) do { (void)0; } while (0)
#endif
#ifndef log_w
#define log_w(fmt, ...) do { (void)0; } while (0)
#endif
#ifndef log_i
#define log_i(fmt, ...) do { (void)0; } while (0)
#endif
#ifndef log_d
#define log_d(fmt, ...) do { (void)0; } while (0)
#endif
#ifndef log_v
#define log_v(fmt, ...) do { (void)0; } while (0)
#endif
#endif

/* Шаблонные min/max вместо макросов, чтобы не ломать std::min/std::max. */
#ifndef _min
#define _min(a, b) ((a) < (b) ? (a) : (b))
#endif
#ifndef _max
#define _max(a, b) ((a) > (b) ? (a) : (b))
#endif

#ifndef PS_PTR_CLASS
#define PS_PTR_CLASS 1

template <typename A, typename B>
static inline constexpr auto omnia_codec_min(A a, B b) -> decltype((a < b) ? a : b)
{
    return (a < b) ? a : b;
}

template <typename A, typename B>
static inline constexpr auto omnia_codec_max(A a, B b) -> decltype((a > b) ? a : b)
{
    return (a > b) ? a : b;
}

using std::min;
using std::max;

template <typename A, typename B,
          typename std::enable_if<!std::is_same<A, B>::value &&
                                  std::is_arithmetic<A>::value &&
                                  std::is_arithmetic<B>::value, int>::type = 0>
static inline constexpr auto min(A a, B b) -> decltype((a < b) ? a : b)
{
    return (a < b) ? a : b;
}

template <typename A, typename B,
          typename std::enable_if<!std::is_same<A, B>::value &&
                                  std::is_arithmetic<A>::value &&
                                  std::is_arithmetic<B>::value, int>::type = 0>
static inline constexpr auto max(A a, B b) -> decltype((a > b) ? a : b)
{
    return (a > b) ? a : b;
}

/* Владеющий указатель с размещением СТРОГО в Octal PSRAM.
 * Корректно вызывает placement-new и деструкторы для нетривиальных типов
 * (например, ps_ptr<ps_ptr<int32_t>> в vorbis_decoder.cpp). */
template <typename T>
class ps_ptr {
private:
    T *ptr_ = nullptr;
    size_t bytes_ = 0U;
    size_t count_ = 0U;

    void destroy_elements()
    {
        if (!ptr_) return;
        if constexpr (!std::is_trivially_destructible<T>::value) {
            for (size_t i = count_; i-- > 0U;) {
                ptr_[i].~T();
            }
        }
        ps_free(ptr_);
        ptr_ = nullptr;
        bytes_ = 0U;
        count_ = 0U;
    }

    void allocate_bytes(size_t total_bytes)
    {
        destroy_elements();
        if (total_bytes == 0U) return;
        void *raw = ps_calloc(1U, total_bytes);
        if (!raw) return;
        ptr_ = static_cast<T *>(raw);
        bytes_ = total_bytes;
        count_ = total_bytes / sizeof(T);
        if constexpr (!std::is_trivially_default_constructible<T>::value) {
            for (size_t i = 0U; i < count_; ++i) {
                new (&ptr_[i]) T();
            }
        }
    }

public:
    ps_ptr() = default;
    ~ps_ptr() { destroy_elements(); }

    ps_ptr(const ps_ptr &) = delete;
    ps_ptr &operator=(const ps_ptr &) = delete;

    ps_ptr(ps_ptr &&other) noexcept
        : ptr_(other.ptr_), bytes_(other.bytes_), count_(other.count_)
    {
        other.ptr_ = nullptr;
        other.bytes_ = 0U;
        other.count_ = 0U;
    }

    ps_ptr &operator=(ps_ptr &&other) noexcept
    {
        if (this != &other) {
            destroy_elements();
            ptr_ = other.ptr_;
            bytes_ = other.bytes_;
            count_ = other.count_;
            other.ptr_ = nullptr;
            other.bytes_ = 0U;
            other.count_ = 0U;
        }
        return *this;
    }

    bool alloc(size_t size_bytes, const char * = nullptr, bool = true)
    {
        allocate_bytes(size_bytes);
        return ptr_ != nullptr;
    }

    bool alloc(const char * = nullptr)
    {
        allocate_bytes(sizeof(T));
        return ptr_ != nullptr;
    }

    bool alloc_array(size_t count, const char * = nullptr)
    {
        if (count > SIZE_MAX / sizeof(T)) {
            destroy_elements();
            return false;
        }
        allocate_bytes(count * sizeof(T));
        return ptr_ != nullptr;
    }

    bool calloc(size_t num_elements, const char * = nullptr, bool = true)
    {
        return alloc_array(num_elements);
    }

    void clear()
    {
        if (!ptr_ || bytes_ == 0U) return;
        if constexpr (std::is_trivially_copyable<T>::value) {
            std::memset(ptr_, 0, bytes_);
        } else {
            for (size_t i = 0U; i < count_; ++i) {
                ptr_[i].~T();
                new (&ptr_[i]) T();
            }
        }
    }

    void reset() { destroy_elements(); }

    size_t size() const { return bytes_; }
    bool valid() const { return ptr_ != nullptr; }
    explicit operator bool() const { return ptr_ != nullptr; }

    T *get() { return ptr_; }
    const T *get() const { return ptr_; }
    const T *c_get() const { return ptr_; }

    T *operator->() { return ptr_; }
    const T *operator->() const { return ptr_; }
    T &operator*() { return *ptr_; }
    const T &operator*() const { return *ptr_; }
    T &operator[](size_t i) { return ptr_[i]; }
    const T &operator[](size_t i) const { return ptr_[i]; }
    T &at(size_t i) { return ptr_[i]; }
    const T &at(size_t i) const { return ptr_[i]; }

    /* Строковые помощники (для parseOpusComment / parseVorbisComment, T == char). */
    template <typename U = T,
              typename std::enable_if<std::is_same<U, char>::value, int>::type = 0>
    void assign(const char *src, size_t len)
    {
        if (!src || len == 0U) {
            reset();
            return;
        }
        allocate_bytes(len + 1U);
        if (!ptr_) return;
        std::memcpy(ptr_, src, len);
        ptr_[len] = '\0';
    }

    template <typename U = T,
              typename std::enable_if<std::is_same<U, char>::value, int>::type = 0>
    void assign(const char *src)
    {
        assign(src, src ? std::strlen(src) : 0U);
    }

    template <typename U = T,
              typename std::enable_if<std::is_same<U, char>::value, int>::type = 0>
    void append(const char *src, size_t add_len)
    {
        if (!src || add_len == 0U) return;
        const size_t cur_len = ptr_ ? std::strlen(ptr_) : 0U;
        char *buf = static_cast<char *>(ps_malloc(cur_len + add_len + 1U));
        if (!buf) return;
        if (cur_len > 0U) std::memcpy(buf, ptr_, cur_len);
        std::memcpy(buf + cur_len, src, add_len);
        buf[cur_len + add_len] = '\0';
        ps_free(ptr_);
        ptr_ = buf;
        bytes_ = cur_len + add_len + 1U;
        count_ = bytes_;
    }

    template <typename U = T,
              typename std::enable_if<std::is_same<U, char>::value, int>::type = 0>
    void append(const char *src)
    {
        append(src, src ? std::strlen(src) : 0U);
    }

    template <typename U = T,
              typename std::enable_if<std::is_same<U, char>::value, int>::type = 0>
    void clone_from(const ps_ptr<char> &other)
    {
        assign(other.c_get());
    }

    template <typename U = T,
              typename std::enable_if<std::is_same<U, char>::value, int>::type = 0>
    bool starts_with_icase(const char *prefix) const
    {
        if (!ptr_ || !prefix) return false;
        while (*prefix) {
            if (!*ptr_) return false;
            break;
        }
        const char *a = ptr_;
        const char *b = prefix;
        while (*b) {
            if (std::tolower(static_cast<unsigned char>(*a)) !=
                std::tolower(static_cast<unsigned char>(*b))) {
                return false;
            }
            ++a;
            ++b;
        }
        return true;
    }
};

#endif /* PS_PTR_CLASS */
