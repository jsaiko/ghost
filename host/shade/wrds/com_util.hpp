// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// What the COM objects share: a reference count, and a GUID's text for logs.

#pragma once

#include <windows.h>

#include <atomic>
#include <string>

namespace wrds {

// Implements AddRef and Release for a class that implements IUnknown
// through one or more interfaces; it supplies QueryInterface itself.
class RefCounted {
public:
    ULONG add_ref() { return ++refs_; }
    ULONG release()
    {
        ULONG n = --refs_;
        if (n == 0) {
            delete this;
        }
        return n;
    }

protected:
    virtual ~RefCounted() = default;

private:
    std::atomic<ULONG> refs_{1};
};

#define WRDS_IMPLEMENT_REFCOUNT                              \
    ULONG STDMETHODCALLTYPE AddRef() override { return add_ref(); } \
    ULONG STDMETHODCALLTYPE Release() override { return release(); }

std::wstring guid_text(const GUID& g);

// A COM pointer that owns one reference.
template <class T>
class Ref {
public:
    Ref() = default;
    // Adopts a reference the caller already holds.
    static Ref adopt(T* p)
    {
        Ref r;
        r.p_ = p;
        return r;
    }
    explicit Ref(T* p) : p_(p)
    {
        if (p_) {
            p_->AddRef();
        }
    }
    Ref(const Ref& o) : Ref(o.p_) {}
    Ref(Ref&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
    Ref& operator=(Ref o) noexcept
    {
        T* t = p_;
        p_ = o.p_;
        o.p_ = t;
        return *this;
    }
    ~Ref()
    {
        if (p_) {
            p_->Release();
        }
    }
    T* get() const { return p_; }
    T* operator->() const { return p_; }
    explicit operator bool() const { return p_ != nullptr; }
    T** put()
    {
        *this = Ref();
        return &p_;
    }

private:
    T* p_ = nullptr;
};

}  // namespace wrds
