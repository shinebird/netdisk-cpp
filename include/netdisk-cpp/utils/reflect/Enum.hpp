#pragma once

#include "netdisk-cpp/utils/concept/Common.hpp"

#include <functional>
#include <stdexcept>
#include <string>

#include <boost/describe/enum_from_string.hpp>
#include <boost/describe/enumerators.hpp>
#include <boost/mp11/algorithm.hpp>

namespace netdisk::utils::reflect
{
    /// @tparam F 枚举名处理函数
    template <Enum T, typename F = std::identity>
    auto getEnumName(T value, F transform = {}) -> std::string
    {
        const char* name = nullptr;
        boost::mp11::mp_for_each<boost::describe::describe_enumerators<T>>(
            [&](auto descriptor)
            {
                if (!name && descriptor.value == value)
                    name = descriptor.name;
            });
        if (!name)
            return {};
        return std::string(std::invoke(transform, name));
    }

    template <Enum T> auto getEnumValue(const std::string& name) -> T
    {
        T value{};
        if (!boost::describe::enum_from_string(name, value))
            throw std::invalid_argument("Unknown enum name");
        return value;
    }
} // namespace netdisk::utils::reflect
