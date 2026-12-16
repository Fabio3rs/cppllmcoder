#pragma once

#include <expected>
#include <optional>
#include <sol/sol.hpp>
#include <string>
#include <type_traits>
#include <utility>

// FieldSpec define como ler um campo de Args tanto por posição quanto por
// chave de tabela. O tipo é deduzido do ponteiro-para-membro.
template <class Args, class Member> struct FieldSpec {
    size_t pos;           // índice posicional (0-based)
    const char *key;      // chave na table { key = ... }
    Member Args::*member; // ponteiro para membro tipado
    Member default_value{};
    bool required = false;
};

// CTAD guide
template <class Args, class Member>
FieldSpec(size_t, const char *, Member Args::*, Member, bool)
    -> FieldSpec<Args, Member>;
template <class Args, class Member>
FieldSpec(size_t, const char *, Member Args::*, Member)
    -> FieldSpec<Args, Member>;

// parse_pos_or_table converte variadic_args em um Args, aceitando tanto
// chamada posicional (fs.ls(".", 2, true)) quanto table (fs.ls{dir="."}).
// Lua numbers from MCP can carry integral values as floats. lua_tointegerx
// accepts exact conversions and rejects fractions and Lua integer overflow.
template <class Args, class... Specs>
std::expected<Args, std::string> parse_pos_or_table(sol::variadic_args va,
                                                    Specs... specs) {
    Args out{};
    const bool named = va.size() == 1 && va[0].is<sol::table>();
    auto read = [&](const auto &spec) -> std::optional<std::string> {
        using T = std::remove_reference_t<decltype(out.*(spec.member))>;
        auto &target = out.*(spec.member);
        target = spec.default_value;
        sol::object value;
        if (named)
            value = va[0].as<sol::table>().template get<sol::object>(spec.key);
        else if (spec.pos < va.size())
            value =
                va[static_cast<sol::variadic_args::difference_type>(spec.pos)]
                    .template as<sol::object>();

        if (!value.valid()) {
            if (!spec.required)
                return std::nullopt;
            if (named)
                return std::string("missing field: ") + spec.key;
            return "missing positional arg at index " +
                   std::to_string(spec.pos);
        }
        if constexpr (std::is_integral_v<T> && !std::is_same_v<T, bool>) {
            if (value.get_type() == sol::type::number) {
                int exact = 0;
                auto *state = value.lua_state();
                value.push();
                const auto number = lua_tointegerx(state, -1, &exact);
                lua_pop(state, 1);
                if (exact && std::in_range<T>(number)) {
                    target = static_cast<T>(number);
                    return std::nullopt;
                }
            }
            return std::string("expected an integer in range for ") + spec.key;
        } else {
            if (!value.is<T>())
                return std::string("type mismatch for ") + spec.key;
            target = value.as<T>();
            return std::nullopt;
        }
    };
    std::optional<std::string> error;
    auto visit = [&](const auto &spec) {
        if (!error)
            error = read(spec);
    };
    (visit(specs), ...);
    if (error)
        return std::unexpected(*error);
    return out;
}
