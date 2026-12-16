#pragma once

#include <chrono>
#include <optional>
#include <string_view>

namespace logonomic::cli_addon::usage_date_detail {

enum class Year_zero { REJECT, ALLOW };

constexpr std::optional<std::chrono::year_month_day> parse(
    std::string_view text, Year_zero year_zero = Year_zero::REJECT)
{
    if (text.size() != 10 || text[4] != '-' || text[7] != '-') {
        return std::nullopt;
    }
    const auto decimal = [](std::string_view component) {
        int value = 0;
        for (const char digit : component) {
            if (digit < '0' || digit > '9') {
                return -1;
            }
            value = value * 10 + digit - '0';
        }
        return value;
    };
    const int year  = decimal(text.substr(0, 4));
    const int month = decimal(text.substr(5, 2));
    const int day   = decimal(text.substr(8, 2));
    if (year < 0 || (year == 0 && year_zero == Year_zero::REJECT) || month <= 0 || day <= 0) {
        return std::nullopt;
    }
    const std::chrono::year_month_day date{std::chrono::year(year),
        std::chrono::month(static_cast<unsigned>(month)), std::chrono::day(static_cast<unsigned>(day))};
    return date.ok() ? std::optional{date} : std::nullopt;
}

} // namespace logonomic::cli_addon::usage_date_detail
