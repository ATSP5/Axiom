// Axiom — minimalny JSON (dla serwera języka LSP i debuggera DAP).
#pragma once
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace ax {

struct Json {
    enum class T { Null, Bool, Num, Str, Arr, Obj } t = T::Null;
    bool b = false;
    double n = 0;
    std::string s;
    std::vector<Json> a;
    std::vector<std::pair<std::string, Json>> o;   // kolejność kluczy zachowana

    Json() = default;
    Json(std::nullptr_t) {}
    Json(bool v) : t(T::Bool), b(v) {}
    Json(int v) : t(T::Num), n(v) {}
    Json(int64_t v) : t(T::Num), n((double)v) {}
    Json(size_t v) : t(T::Num), n((double)v) {}
    Json(double v) : t(T::Num), n(v) {}
    Json(const char* v) : t(T::Str), s(v) {}
    Json(std::string v) : t(T::Str), s(std::move(v)) {}
    static Json arr() { Json j; j.t = T::Arr; return j; }
    static Json obj() { Json j; j.t = T::Obj; return j; }

    bool isNull() const { return t == T::Null; }
    const Json& operator[](const std::string& k) const {
        static const Json null;
        if (t != T::Obj) return null;
        for (auto& p : o) if (p.first == k) return p.second;
        return null;
    }
    Json& set(const std::string& k, Json v) {
        t = T::Obj;
        for (auto& p : o) if (p.first == k) { p.second = std::move(v); return *this; }
        o.emplace_back(k, std::move(v));
        return *this;
    }
    Json& push(Json v) { t = T::Arr; a.push_back(std::move(v)); return *this; }
    std::string str() const { return t == T::Str ? s : std::string(); }
    int64_t num() const { return t == T::Num ? (int64_t)n : 0; }

    std::string dump() const;
    static Json parse(const std::string& text);   // przy błędzie: Null
};

// Komunikaty z nagłówkiem Content-Length na stdin / stdout (LSP, DAP).
bool readMessage(std::string& body);
void sendMessage(const Json& j);

} // namespace ax
