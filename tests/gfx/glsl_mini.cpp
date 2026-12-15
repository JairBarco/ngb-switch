// SPDX-License-Identifier: GPL-3.0-or-later
#include "glsl_mini.hpp"

#include <cctype>
#include <cmath>
#include <stdexcept>
#include <vector>

namespace ngbt {

namespace {

struct Tok {
    enum K { Ident, Num, Sym, End } k = End;
    std::string s;
    double num = 0;
};

std::vector<Tok> lex(const std::string& src) {
    std::vector<Tok> out;
    std::size_t i = 0;
    while (i < src.size()) {
        char c = src[i];
        if (std::isspace(static_cast<unsigned char>(c))) { ++i; continue; }
        if (c == '/' && i + 1 < src.size() && src[i + 1] == '/') {
            while (i < src.size() && src[i] != '\n') ++i;
            continue;
        }
        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            std::size_t j = i;
            while (j < src.size() && (std::isalnum(static_cast<unsigned char>(src[j])) || src[j] == '_')) ++j;
            out.push_back({Tok::Ident, src.substr(i, j - i), 0});
            i = j;
            continue;
        }
        if (std::isdigit(static_cast<unsigned char>(c)) || (c == '.' && i + 1 < src.size() && std::isdigit(static_cast<unsigned char>(src[i + 1])))) {
            std::size_t j = i;
            while (j < src.size() && (std::isdigit(static_cast<unsigned char>(src[j])) || src[j] == '.' || src[j] == 'e' ||
                                      ((src[j] == '-' || src[j] == '+') && (src[j - 1] == 'e')))) ++j;
            Tok t{Tok::Num, src.substr(i, j - i), 0};
            t.num = std::stod(t.s);
            out.push_back(t);
            i = j;
            continue;
        }
        out.push_back({Tok::Sym, std::string(1, c), 0});
        ++i;
    }
    out.push_back({Tok::End, "", 0});
    return out;
}

struct Err : std::runtime_error {
    using std::runtime_error::runtime_error;
};

GVal scalar(double x) {
    GVal v;
    v.n = 1;
    v.v[0] = x;
    return v;
}

GVal binop(const GVal& a, const GVal& b, char op) {
    if (a.n != b.n && a.n != 1 && b.n != 1) throw Err("component count mismatch");
    GVal r;
    r.n = std::max(a.n, b.n);
    for (int i = 0; i < r.n; ++i) {
        double x = a.v[a.n == 1 ? 0 : i], y = b.v[b.n == 1 ? 0 : i];
        switch (op) {
            case '+': r.v[i] = x + y; break;
            case '-': r.v[i] = x - y; break;
            case '*': r.v[i] = x * y; break;
            case '/': r.v[i] = x / y; break;
            case '<': r.v[i] = x < y ? 1.0 : 0.0; break;
        }
    }
    return r;
}

int swz_index(char c) {
    switch (c) {
        case 'r': case 'x': return 0;
        case 'g': case 'y': return 1;
        case 'b': case 'z': return 2;
        case 'a': case 'w': return 3;
    }
    throw Err(std::string("bad swizzle ") + c);
}

class Interp {
public:
    Interp(std::vector<Tok> t, GlslRun& run) : t_(std::move(t)), run_(run) {}

    void run_main() {
        // Find `void main ( ) {`
        std::size_t i = 0;
        for (; i + 4 < t_.size(); ++i)
            if (t_[i].s == "void" && t_[i + 1].s == "main" && t_[i + 2].s == "(" && t_[i + 3].s == ")" && t_[i + 4].s == "{") break;
        if (i + 4 >= t_.size()) throw Err("no main");
        p_ = i + 5;
        while (!(peek().k == Tok::Sym && peek().s == "}")) {
            if (peek().k == Tok::End) throw Err("unterminated main");
            statement();
            if (run_.discarded) return;
        }
    }

private:
    const Tok& peek(std::size_t o = 0) const { return t_[std::min(p_ + o, t_.size() - 1)]; }
    Tok next() { return t_[std::min(p_++, t_.size() - 1)]; }
    void expect(const std::string& s) {
        Tok t = next();
        if (t.s != s) throw Err("expected '" + s + "' got '" + t.s + "'");
    }

    void statement() {
        const Tok& a = peek();
        if (a.k == Tok::Ident && (a.s == "float" || a.s == "vec3" || a.s == "vec4")) {
            int n = a.s == "float" ? 1 : a.s == "vec3" ? 3 : 4;
            next();
            Tok name = next();
            if (name.k != Tok::Ident) throw Err("expected name");
            if (run_.env.count(name.s)) throw Err("redeclaration of " + name.s);
            expect("=");
            GVal v = expr();
            expect(";");
            if (v.n != n) throw Err("type mismatch in declaration of " + name.s);
            run_.env[name.s] = v;
            return;
        }
        if (a.k == Tok::Ident && a.s == "if") {
            next();
            expect("(");
            GVal c = expr();
            expect(")");
            Tok d = next();
            if (d.s != "discard") throw Err("only `if (...) discard;` is supported");
            expect(";");
            if (c.n != 1) throw Err("if needs a scalar");
            if (c.v[0] != 0.0) run_.discarded = true;
            return;
        }
        if (a.k == Tok::Ident) {
            Tok name = next();
            auto it = run_.env.find(name.s);
            if (it == run_.env.end()) throw Err("assignment to undeclared " + name.s);
            std::string mask;
            if (peek().s == ".") {
                next();
                mask = next().s;
            }
            expect("=");
            GVal v = expr();
            expect(";");
            GVal& dst = it->second;
            if (mask.empty()) {
                if (v.n != dst.n) throw Err("type mismatch assigning " + name.s);
                dst = v;
            } else {
                if (static_cast<int>(mask.size()) != v.n) throw Err("write mask size mismatch");
                for (std::size_t k = 0; k < mask.size(); ++k) {
                    int idx = swz_index(mask[k]);
                    if (idx >= dst.n) throw Err("write mask out of range");
                    dst.v[idx] = v.v[k];
                }
            }
            return;
        }
        throw Err("unsupported statement at '" + a.s + "'");
    }

    GVal expr() {
        GVal a = add();
        if (peek().s == "<") {
            next();
            GVal b = add();
            return binop(a, b, '<');
        }
        return a;
    }
    GVal add() {
        GVal a = mul();
        while (peek().k == Tok::Sym && (peek().s == "+" || peek().s == "-")) {
            char op = next().s[0];
            a = binop(a, mul(), op);
        }
        return a;
    }
    GVal mul() {
        GVal a = unary();
        while (peek().k == Tok::Sym && (peek().s == "*" || peek().s == "/")) {
            char op = next().s[0];
            a = binop(a, unary(), op);
        }
        return a;
    }
    GVal unary() {
        if (peek().k == Tok::Sym && peek().s == "-") {
            next();
            GVal v = unary();
            for (int i = 0; i < v.n; ++i) v.v[i] = -v.v[i];
            return v;
        }
        return postfix();
    }
    GVal postfix() {
        GVal v = primary();
        while (peek().k == Tok::Sym && peek().s == ".") {
            next();
            std::string sw = next().s;
            if (sw.empty() || sw.size() > 4) throw Err("bad swizzle");
            GVal r;
            r.n = static_cast<int>(sw.size());
            for (std::size_t k = 0; k < sw.size(); ++k) {
                int idx = swz_index(sw[k]);
                if (idx >= v.n) throw Err("swizzle out of range");
                r.v[k] = v.v[idx];
            }
            v = r;
        }
        return v;
    }
    std::vector<GVal> args() {
        std::vector<GVal> a;
        expect("(");
        if (peek().s != ")") {
            a.push_back(expr());
            while (peek().s == ",") {
                next();
                a.push_back(expr());
            }
        }
        expect(")");
        return a;
    }
    GVal call(const std::string& f, const std::vector<GVal>& a) {
        auto need = [&](std::size_t n) {
            if (a.size() != n) throw Err(f + ": wrong argument count");
        };
        auto each = [&](const GVal& x, double (*fn)(double)) {
            GVal r = x;
            for (int i = 0; i < r.n; ++i) r.v[i] = fn(r.v[i]);
            return r;
        };
        if (f == "vec3" || f == "vec4") {
            int n = f == "vec3" ? 3 : 4;
            GVal r;
            r.n = n;
            if (a.size() == 1 && a[0].n == 1) {
                for (int i = 0; i < n; ++i) r.v[i] = a[0].v[0];
                return r;
            }
            int k = 0;
            for (const GVal& x : a)
                for (int i = 0; i < x.n; ++i) {
                    if (k >= n) throw Err(f + ": too many components");
                    r.v[k++] = x.v[i];
                }
            if (k != n) throw Err(f + ": too few components");
            return r;
        }
        if (f == "max" || f == "min") {
            need(2);
            GVal r;
            r.n = std::max(a[0].n, a[1].n);
            if (a[1].n != 1 && a[1].n != a[0].n) throw Err(f + ": mismatch");
            for (int i = 0; i < r.n; ++i) {
                double x = a[0].v[a[0].n == 1 ? 0 : i], y = a[1].v[a[1].n == 1 ? 0 : i];
                r.v[i] = f == "max" ? std::max(x, y) : std::min(x, y);
            }
            return r;
        }
        if (f == "clamp") {
            need(3);
            GVal r = a[0];
            for (int i = 0; i < r.n; ++i) {
                double lo = a[1].v[a[1].n == 1 ? 0 : i], hi = a[2].v[a[2].n == 1 ? 0 : i];
                r.v[i] = std::min(std::max(r.v[i], lo), hi);
            }
            return r;
        }
        if (f == "dot") {
            need(2);
            if (a[0].n != a[1].n) throw Err("dot: mismatch");
            double s = 0;
            for (int i = 0; i < a[0].n; ++i) s += a[0].v[i] * a[1].v[i];
            return scalar(s);
        }
        if (f == "mix") {
            need(3);
            if (a[0].n != a[1].n) throw Err("mix: mismatch");
            GVal r = a[0];
            for (int i = 0; i < r.n; ++i) {
                double t = a[2].v[a[2].n == 1 ? 0 : i];
                r.v[i] = a[0].v[i] * (1.0 - t) + a[1].v[i] * t;
            }
            return r;
        }
        if (f == "step") {
            need(2);
            GVal r = a[1];
            for (int i = 0; i < r.n; ++i) r.v[i] = a[1].v[i] < a[0].v[a[0].n == 1 ? 0 : i] ? 0.0 : 1.0;
            return r;
        }
        if (f == "floor") { need(1); return each(a[0], [](double x) { return std::floor(x); }); }
        if (f == "abs") { need(1); return each(a[0], [](double x) { return std::fabs(x); }); }
        if (f == "mod") {
            need(2);
            GVal r = a[0];
            for (int i = 0; i < r.n; ++i) {
                double y = a[1].v[a[1].n == 1 ? 0 : i];
                r.v[i] = r.v[i] - y * std::floor(r.v[i] / y);
            }
            return r;
        }
        throw Err("unsupported function " + f);
    }
    GVal primary() {
        Tok t = next();
        if (t.k == Tok::Num) return scalar(t.num);
        if (t.k == Tok::Sym && t.s == "(") {
            GVal v = expr();
            expect(")");
            return v;
        }
        if (t.k == Tok::Ident) {
            if (peek().s == "(") return call(t.s, args());
            auto it = run_.env.find(t.s);
            if (it == run_.env.end()) throw Err("undefined " + t.s);
            return it->second;
        }
        throw Err("unexpected '" + t.s + "'");
    }

    std::vector<Tok> t_;
    std::size_t p_ = 0;
    GlslRun& run_;
};

}  // namespace

bool glsl_mini_run(const std::string& source, GlslRun& run) {
    try {
        Interp in(lex(source), run);
        in.run_main();
        return true;
    } catch (const std::exception& e) {
        run.error = e.what();
        return false;
    }
}

}  // namespace ngbt
