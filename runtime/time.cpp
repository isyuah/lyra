#include "managed.h"
#include "strings.h"

#include <chrono>
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>
#include <uv.h>

extern "C" std::uint8_t lyraInstantValid(std::int64_t seconds, std::int64_t nanoseconds);
extern "C" std::uint8_t lyraTimeOfDayValid(std::int64_t nanoseconds);

namespace {

using namespace std::chrono;

struct Timestamp { std::int64_t seconds, nanoseconds, offsetMinutes; };

const Timestamp* timestamp(Timestamp value) {
    auto* result = static_cast<Timestamp*>(lyraGcAllocAtomic(sizeof(Timestamp)));
    *result = value;
    return result;
}

int digits(const char* text, int count) {
    int value = 0;
    for (int index = 0; index < count; ++index) {
        if (text[index] < '0' || text[index] > '9') return -1;
        value = value * 10 + text[index] - '0';
    }
    return value;
}

year_month_day parseDate(const char* value) {
    if (value[4] != '-' || value[7] != '-') return {};
    auto parsedYear = digits(value, 4);
    auto parsedMonth = digits(value + 5, 2);
    auto parsedDay = digits(value + 8, 2);
    if (parsedYear <= 0 || parsedMonth <= 0 || parsedDay <= 0) return {};
    return year{parsedYear} / static_cast<unsigned>(parsedMonth) / static_cast<unsigned>(parsedDay);
}

std::int64_t packedDate(year_month_day date) {
    return static_cast<int>(date.year()) * 10000 + static_cast<unsigned>(date.month()) * 100 + static_cast<unsigned>(date.day());
}

sys_seconds localTime(std::int64_t epochSeconds, std::int64_t offsetMinutes) { return sys_seconds{seconds{epochSeconds}} + minutes{offsetMinutes}; }

constexpr auto dayNanos = duration_cast<nanoseconds>(days{1}).count();
constexpr std::int64_t secondNanos = 1000000000;
using Wide = __int128_t;

Wide nanosecondCount(std::int64_t seconds, std::int64_t nanoseconds) {
    return static_cast<Wide>(seconds) * secondNanos + nanoseconds;
}

const Timestamp* durationValue(Wide count) {
    auto seconds = count / secondNanos;
    auto nanoseconds = count % secondNanos;
    if (nanoseconds < 0) {
        --seconds;
        nanoseconds += secondNanos;
    }
    if (seconds < INT64_MIN || seconds > INT64_MAX) return nullptr;
    return timestamp({static_cast<std::int64_t>(seconds), static_cast<std::int64_t>(nanoseconds), 0});
}

year_month_day unpackDate(std::int64_t date) {
    return year{static_cast<int>(date / 10000)} / static_cast<unsigned>(date / 100 % 100) / static_cast<unsigned>(date % 100);
}

int64_t parseTime(std::string_view text, std::size_t& cursor) {
    if (text.size() < 8 || text[2] != ':' || text[5] != ':') return -1;
    int hour = digits(text.data(), 2), minute = digits(text.data() + 3, 2), second = digits(text.data() + 6, 2);
    if (hour < 0 || hour >= 24 || minute < 0 || minute >= 60 || second < 0 || second >= 60) return -1;
    int64_t result = duration_cast<nanoseconds>(hours{hour} + minutes{minute} + seconds{second}).count();
    cursor = 8;
    if (cursor < text.size() && text[cursor] == '.') {
        auto begin = ++cursor;
        while (cursor < text.size() && text[cursor] >= '0' && text[cursor] <= '9') ++cursor;
        auto count = cursor - begin;
        if (!count || count > 9) return -1;
        int64_t fraction = digits(text.data() + begin, static_cast<int>(count));
        for (; count < 9; ++count) fraction *= 10;
        result += fraction;
    }
    return result;
}

struct ZoneType { int offset; bool daylight; std::string abbreviation; };

struct ZoneRule {
    enum class Calendar { Julian, DayOfYear, MonthWeekDay };
    enum class Clock { Wall, Standard, Utc };

    Calendar calendar;
    int day, month{}, week{};
    int time{7200};
    Clock clock{Clock::Wall};

    std::int64_t at(year y, int priorOffset, int standardOffset) const {
        auto first = sys_days{y / 1 / 1};
        sys_days date;
        if (calendar == Calendar::MonthWeekDay) {
            date = sys_days{y / static_cast<unsigned>(month) / weekday{static_cast<unsigned>(day)}[static_cast<unsigned>(week)]};
            if (static_cast<unsigned>(year_month_day{date}.month()) != static_cast<unsigned>(month)) date -= days{7};
        } else {
            auto index = day;
            if (calendar == Calendar::Julian) index = day - 1 + (y.is_leap() && day >= 60);
            date = first + days{index};
        }
        const auto offset = clock == Clock::Wall ? priorOffset : clock == Clock::Standard ? standardOffset : 0;
        return (date + seconds{time - offset}).time_since_epoch().count();
    }
};

struct ZoneFuture {
    ZoneType standard, daylight;
    std::optional<ZoneRule> start, end;

    const ZoneType& at(std::int64_t tick) const {
        if (!start) return standard;
        auto current = year_month_day{floor<days>(sys_seconds{seconds{tick}})}.year();
        auto mostRecent = INT64_MIN;
        bool inDaylight = false;
        for (auto y = current - years{1}; y <= current + years{1}; y += years{1}) {
            const auto begins = start->at(y, standard.offset, standard.offset);
            const auto ends = end->at(y, daylight.offset, standard.offset);
            if (begins <= tick && begins > mostRecent) { mostRecent = begins; inDaylight = true; }
            if (ends <= tick && ends > mostRecent) { mostRecent = ends; inDaylight = false; }
        }
        return inDaylight ? daylight : standard;
    }
};

class Footer {
public:
    explicit Footer(std::string_view text) : input(text) {}

    std::optional<ZoneFuture> parse() {
        auto standard = abbreviation();
        auto offset = hms(24);
        if (standard.empty() || !offset) return std::nullopt;
        ZoneFuture result{.standard = {-*offset, false, standard}};
        if (input.empty()) return result;
        auto daylight = abbreviation();
        if (daylight.empty()) return std::nullopt;
        result.daylight = {result.standard.offset + 3600, true, daylight};
        if (!input.starts_with(',')) {
            auto saved = hms(24);
            if (!saved) return std::nullopt;
            result.daylight.offset = -*saved;
        }
        if (!take(',')) return std::nullopt;
        result.start = rule();
        if (!result.start || !take(',')) return std::nullopt;
        result.end = rule();
        if (!result.end || !input.empty()) return std::nullopt;
        return result;
    }

private:
    std::string_view input;

    bool take(char token) {
        if (!input.starts_with(token)) return false;
        input.remove_prefix(1);
        return true;
    }

    std::optional<int> number(int maximum) {
        int value = 0;
        std::size_t count = 0;
        while (count < input.size() && input[count] >= '0' && input[count] <= '9') {
            value = value * 10 + input[count++] - '0';
            if (value > maximum) return std::nullopt;
        }
        if (!count) return std::nullopt;
        input.remove_prefix(count);
        return value;
    }

    static bool letter(char value) { return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z'); }

    std::string abbreviation() {
        auto bracketed = take('<');
        std::size_t count = 0;
        while (count < input.size()) {
            const auto value = input[count];
            if (!letter(value) && !(bracketed && ((value >= '0' && value <= '9') || value == '+' || value == '-'))) break;
            ++count;
        }
        if (count < 3) return {};
        std::string result{input.substr(0, count)};
        input.remove_prefix(count);
        if (bracketed && !take('>')) return {};
        return result;
    }

    std::optional<int> hms(int maxHour) {
        auto negative = take('-');
        if (!negative) take('+');
        auto hours = number(maxHour);
        if (!hours) return std::nullopt;
        int value = *hours * 3600;
        if (take(':')) {
            auto minutes = number(59);
            if (!minutes) return std::nullopt;
            value += *minutes * 60;
            if (take(':')) {
                auto seconds = number(59);
                if (!seconds) return std::nullopt;
                value += *seconds;
            }
        }
        return negative ? -value : value;
    }

    std::optional<ZoneRule> rule() {
        using Calendar = ZoneRule::Calendar;
        ZoneRule result{};
        if (take('M')) {
            auto month = number(12);
            if (!month || *month < 1 || !take('.')) return std::nullopt;
            auto week = number(5);
            if (!week || *week < 1 || !take('.')) return std::nullopt;
            auto day = number(6);
            if (!day) return std::nullopt;
            result = {Calendar::MonthWeekDay, *day, *month, *week};
        } else {
            auto julian = take('J');
            auto day = number(365);
            if (!day || (julian && *day == 0)) return std::nullopt;
            result = {julian ? Calendar::Julian : Calendar::DayOfYear, *day};
        }
        if (take('/')) {
            auto time = hms(167);
            if (!time) return std::nullopt;
            result.time = *time;
            if (take('s')) result.clock = ZoneRule::Clock::Standard;
            else if (take('u') || take('g') || take('z')) result.clock = ZoneRule::Clock::Utc;
            else take('w');
        }
        return result;
    }
};

struct ZoneData {
    std::vector<std::int64_t> transitions;
    std::vector<std::uint8_t> changes;
    std::vector<ZoneType> types;
    std::vector<int> offsets;
    std::optional<ZoneFuture> future;

    const ZoneType& at(std::int64_t point) const {
        auto next = std::upper_bound(transitions.begin(), transitions.end(), point);
        if (future && next == transitions.end() && (transitions.empty() || point > transitions.back())) return future->at(point);
        if (next == transitions.begin()) return types.front();
        return types[changes[static_cast<std::size_t>(next - transitions.begin() - 1)]];
    }
};

struct TzifHeader {
    char version;
    std::uint32_t utc, standard, leaps, times, types, chars;

    std::size_t blockSize(unsigned width) const {
        return std::size_t{times} * (width + 1) + std::size_t{types} * 6 + chars +
            std::size_t{leaps} * (width + 4) + standard + utc;
    }
};

template<class Value>
Value bigEndian(std::string_view input) {
    using Unsigned = std::make_unsigned_t<Value>;
    Unsigned value = 0;
    for (auto byte : input.substr(0, sizeof(Value))) value = (value << 8) | static_cast<unsigned char>(byte);
    return std::bit_cast<Value>(value);
}

std::optional<TzifHeader> tzifHeader(std::string_view& input) {
    if (input.size() < 44 || !input.starts_with("TZif")) return std::nullopt;
    const auto version = input[4];
    if (version && version != '2' && version != '3' && version != '4') return std::nullopt;
    TzifHeader header{version, bigEndian<std::uint32_t>(input.substr(20)), bigEndian<std::uint32_t>(input.substr(24)),
        bigEndian<std::uint32_t>(input.substr(28)), bigEndian<std::uint32_t>(input.substr(32)),
        bigEndian<std::uint32_t>(input.substr(36)), bigEndian<std::uint32_t>(input.substr(40))};
    input.remove_prefix(44);
    if (!header.types || header.types > 256 || !header.chars ||
        (header.utc && header.utc != header.types) || (header.standard && header.standard != header.types)) return std::nullopt;
    return header;
}

std::unique_ptr<ZoneData> parseZone(std::string_view input) {
    auto header = tzifHeader(input);
    if (!header || header->blockSize(4) > input.size()) return {};
    unsigned width = 4;
    if (header->version) {
        auto version = header->version;
        input.remove_prefix(header->blockSize(width));
        header = tzifHeader(input);
        if (!header || header->version != version) return {};
        width = 8;
    }
    if (header->leaps || header->blockSize(width) > input.size()) return {};
    auto result = std::make_unique<ZoneData>();
    for (std::size_t index = 0; index < header->times; ++index) {
        auto field = input.substr(index * width);
        const auto instant = width == 8 ? bigEndian<std::int64_t>(field) : bigEndian<std::int32_t>(field);
        if (!result->transitions.empty() && instant <= result->transitions.back()) return {};
        result->transitions.push_back(instant);
    }
    const auto changes = input.substr(std::size_t{header->times} * width, header->times);
    for (auto entry : changes) {
        auto index = static_cast<std::uint8_t>(entry);
        if (index >= header->types) return {};
        result->changes.push_back(index);
    }
    input.remove_prefix(std::size_t{header->times} * (width + 1));
    const auto names = input.substr(header->types * 6, header->chars);
    for (std::size_t index = 0; index < header->types; ++index) {
        auto type = input.substr(index * 6, 6);
        auto offset = bigEndian<std::int32_t>(type);
        const auto daylight = type[4];
        const auto start = static_cast<std::uint8_t>(type[5]);
        if (offset == INT32_MIN || (daylight != 0 && daylight != 1) || start >= names.size()) return {};
        const auto end = names.find('\0', start);
        if (end == names.npos || !lyraUtf8Valid(names.data() + start, end - start)) return {};
        result->types.push_back({offset, daylight != 0, std::string{names.substr(start, end - start)}});
        result->offsets.push_back(offset);
    }
    input.remove_prefix(header->types * 6 + header->chars);
    for (auto flag : input.substr(0, header->standard + header->utc)) if (flag != 0 && flag != 1) return {};
    input.remove_prefix(header->standard + header->utc);
    if (width == 8) {
        if (input.size() < 2 || !input.starts_with('\n') || !input.ends_with('\n')) return {};
        const auto footer = input.substr(1, input.size() - 2);
        if (!footer.empty()) {
            result->future = Footer(footer).parse();
            if (!result->future) return {};
            result->offsets.push_back(result->future->standard.offset);
            if (result->future->start) result->offsets.push_back(result->future->daylight.offset);
        }
    } else if (!input.empty()) return {};
    std::ranges::sort(result->offsets);
    result->offsets.erase(std::unique(result->offsets.begin(), result->offsets.end()), result->offsets.end());
    return result;
}

struct ZoneHandle { ZoneData* data; std::int64_t status; };
struct LocalZoneTime { std::int64_t date, time; int offset; bool daylight; const void* abbreviation; };
struct ZoneCandidates { std::size_t count{}; int status{}; std::array<std::int64_t, 258> seconds{}; };

const ZoneHandle* zoneHandle(std::unique_ptr<ZoneData> data, std::int64_t status) {
    if (!data && status == 0) status = -1;
    auto* handle = static_cast<ZoneHandle*>(lyraGcAllocAtomic(sizeof(ZoneHandle)));
    *handle = {data.release(), status};
    if (handle->data) lyraGcFinalizeUnordered(handle, [](void* value, void*) { delete static_cast<ZoneHandle*>(value)->data; });
    return handle;
}

bool zoneName(std::string_view name) {
    while (!name.empty()) {
        auto separator = name.find('/');
        auto part = name.substr(0, separator);
        if (part.empty() || part == "." || part == "..") return false;
        if (part.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_+-.") != part.npos) return false;
        if (separator == name.npos) return true;
        name.remove_prefix(separator + 1);
    }
    return false;
}

constexpr std::size_t maxZoneBytes = 1024 * 1024;

}

extern "C" std::int64_t lyraDateParse(const void* value) {
    if (lyraStringLength(value) != 10) return 0;
    auto date = parseDate(lyraStringBytes(value));
    return date.ok() ? packedDate(date) : 0;
}

extern "C" std::int64_t lyraDateAddDays(std::int64_t value, std::int64_t count) {
    constexpr auto first = sys_days{year{1}/1/1};
    constexpr auto last = sys_days{year{9999}/12/31};
    auto date = sys_days{unpackDate(value)};
    if (count < (first - date).count() || count > (last - date).count()) return 0;
    return packedDate(year_month_day{date + days{count}});
}

extern "C" std::int64_t lyraDateDaysSince(std::int64_t value, std::int64_t earlier) {
    return (sys_days{unpackDate(value)} - sys_days{unpackDate(earlier)}).count();
}

extern "C" const Timestamp* lyraDateTimeParse(const void* value) {
    auto length = lyraStringLength(value);
    auto text = lyraStringBytes(value);
    if (length < 20 || length > 35 || text[10] != 'T') return nullptr;
    auto date = parseDate(text);
    std::size_t clockEnd{};
    auto clock = parseTime({text + 11, length - 11}, clockEnd);
    auto cursor = clockEnd + 11;
    if (!date.ok() || clock < 0 || cursor == length) return nullptr;
    int offset = 0;
    if (text[cursor] == 'Z' && length - cursor == 1) {
        offset = 0;
    } else {
        auto sign = text[cursor];
        if ((sign != '+' && sign != '-') || length - cursor != 6 || text[cursor + 3] != ':') return nullptr;
        auto hours = digits(text + cursor + 1, 2), minutes = digits(text + cursor + 4, 2);
        if (hours < 0 || hours >= 24 || minutes < 0 || minutes >= 60) return nullptr;
        offset = hours * 60 + minutes;
        if (sign == '-') {
            if (offset == 0) return nullptr;
            offset = -offset;
        }
    }
    auto whole = sys_days{date} + duration_cast<seconds>(nanoseconds{clock}) - minutes{offset};
    auto utcDate = year_month_day{floor<days>(whole)};
    if (utcDate.year() < year{1} || utcDate.year() > year{9999}) return nullptr;
    return timestamp({whole.time_since_epoch().count(), clock % 1000000000, offset});
}

extern "C" int64_t lyraTimeOfDayParse(const void* value) {
    const auto length = lyraStringLength(value);
    std::size_t cursor{};
    auto result = parseTime({lyraStringBytes(value), length}, cursor);
    return cursor == length ? result : -1;
}

extern "C" uint8_t lyraTimeOfDayValid(int64_t nanoseconds) { return nanoseconds >= 0 && nanoseconds < dayNanos; }

extern "C" uint8_t lyraInstantValid(int64_t seconds, int64_t nanoseconds) {
    constexpr auto lower = duration_cast<std::chrono::seconds>(sys_days{year{1}/1/1}.time_since_epoch()).count();
    constexpr auto upper = duration_cast<std::chrono::seconds>(sys_days{year{10000}/1/1}.time_since_epoch()).count();
    return seconds >= lower && seconds < upper && nanoseconds >= 0 && nanoseconds < 1000000000;
}

extern "C" const Timestamp* lyraTimeNow() {
    uv_timeval64_t value;
    if (uv_gettimeofday(&value) != 0) return nullptr;
    return timestamp({value.tv_sec, value.tv_usec * 1000, 0});
}

extern "C" std::uint64_t lyraTimeMonotonic() { return uv_hrtime(); }

extern "C" const Timestamp* lyraDurationFromParts(std::int64_t seconds, std::int64_t nanoseconds) {
    return durationValue(nanosecondCount(seconds, nanoseconds));
}

extern "C" const Timestamp* lyraDurationCombine(std::int64_t seconds, std::int64_t nanoseconds,
                                                 std::int64_t otherSeconds, std::int64_t otherNanoseconds, std::uint8_t subtract) {
    auto right = nanosecondCount(otherSeconds, otherNanoseconds);
    return durationValue(nanosecondCount(seconds, nanoseconds) + (subtract ? -right : right));
}

extern "C" const Timestamp* lyraDurationScale(std::int64_t seconds, std::int64_t nanoseconds, std::int64_t factor) {
    const auto count = nanosecondCount(seconds, nanoseconds);
    Wide product;
    if (__builtin_mul_overflow(count, static_cast<Wide>(factor), &product)) return nullptr;
    return durationValue(product);
}

extern "C" const Timestamp* lyraDurationDivide(std::int64_t seconds, std::int64_t nanoseconds, std::int64_t divisor) {
    return divisor ? durationValue(nanosecondCount(seconds, nanoseconds) / divisor) : nullptr;
}

extern "C" const Timestamp* lyraDurationRound(int64_t seconds, int64_t nanoseconds, int64_t stepSeconds,
    int64_t stepNanosecond, int64_t mode) {
    auto step = nanosecondCount(stepSeconds, stepNanosecond);
    if (step <= 0) return nullptr;
    auto value = nanosecondCount(seconds, nanoseconds);
    auto quotient = value / step;
    auto remainder = value % step;
    if (remainder == 0) return durationValue(value);
    const bool negative = remainder < 0;
    const auto twice = (negative ? -remainder : remainder) * 2;
    const auto sign = negative ? -1 : 1;
    switch (mode) {
        case 0: return nullptr;
        case 1: break;
        case 2: if (negative) --quotient; break;
        case 3: if (!negative) ++quotient; break;
        case 4: if (twice >= step) quotient += sign; break;
        case 5: if (twice > step || (twice == step && quotient % 2 != 0)) quotient += sign; break;
        case 6: quotient += sign; break;
        default: std::abort();
    }
    return durationValue(quotient * step);
}

extern "C" const Timestamp* lyraDurationParse(const void* value) {
    auto input = std::string_view(lyraStringBytes(value), lyraStringLength(value));
    if (input.empty()) return nullptr;
    const auto negative = input.front() == '-';
    if (negative || input.front() == '+') input.remove_prefix(1);
    if (input == "0") return durationValue(0);
    if (input.empty()) return nullptr;

    constexpr auto digit = [](char c) { return c >= '0' && c <= '9'; };
    constexpr std::pair<std::string_view, int64_t> units[] = {{"ns", 1}, {"us", 1000}, {"\xc2\xb5s", 1000},
        {"\xce\xbcs", 1000}, {"ms", 1000000}, {"s", 1000000000}, {"m", 60000000000}, {"h", 3600000000000}};
    const Wide limit = negative ? -nanosecondCount(INT64_MIN, 0) : nanosecondCount(INT64_MAX, 999999999);
    Wide total = 0;
    std::size_t pos = 0;
    while (pos < input.size()) {
        const auto begin = pos;
        Wide whole = 0;
        while (pos < input.size() && digit(input[pos])) {
            const auto next = input[pos++] - '0';
            if (whole > (limit - next) / 10) return nullptr;
            whole = whole * 10 + next;
        }
        const bool hasWhole = pos != begin;
        auto fracBegin = pos, fracEnd = pos;
        if (pos < input.size() && input[pos] == '.') {
            fracBegin = ++pos;
            while (pos < input.size() && digit(input[pos])) ++pos;
            fracEnd = pos;
            if (fracBegin == fracEnd) return nullptr;
        } else if (!hasWhole) return nullptr;

        int64_t unit = 0;
        for (const auto& [symbol, nanos] : units) {
            if (input.substr(pos).starts_with(symbol)) { pos += symbol.size(); unit = nanos; break; }
        }
        if (!unit || whole > (limit - total) / unit) return nullptr;
        total += whole * unit;
        int64_t fraction = 0;
        // Long fractions can be evaluated exactly at nanosecond precision, one decimal digit at a time.
        while (fracEnd > fracBegin) fraction = (fraction + (input[--fracEnd] - '0') * unit) / 10;
        if (fraction > limit - total) return nullptr;
        total += fraction;
    }
    return durationValue(negative ? -total : total);
}

extern "C" const void* lyraDurationText(int64_t seconds, int64_t nanoseconds) {
    auto total = nanosecondCount(seconds, nanoseconds);
    char buffer[40];
    auto* end = buffer;
    if (total < 0) { *end++ = '-'; total = -total; }
    end = std::to_chars(end, buffer + sizeof(buffer), static_cast<uint64_t>(total / 1000000000)).ptr;
    auto fraction = static_cast<uint32_t>(total % 1000000000);
    if (fraction) {
        *end++ = '.';
        for (auto scale = 100000000U; fraction; scale /= 10) {
            *end++ = '0' + fraction / scale;
            fraction %= scale;
        }
    }
    *end++ = 's';
    return lyraStringFromBytes(buffer, end - buffer);
}

extern "C" const Timestamp* lyraDurationWhole(int64_t seconds, int64_t nanoseconds, int64_t unit) {
    const auto count = nanosecondCount(seconds, nanoseconds) / unit;
    if (count < INT64_MIN || count > INT64_MAX) return nullptr;
    return timestamp({static_cast<int64_t>(count), 0, 0});
}

extern "C" std::int64_t lyraDurationTimerMs(std::int64_t seconds, std::int64_t nanoseconds) {
    if (seconds < 0) return 0;
    auto milliseconds = (nanosecondCount(seconds, nanoseconds) + 999999) / 1000000;
    return milliseconds > INT64_MAX ? INT64_MAX : static_cast<std::int64_t>(milliseconds);
}

extern "C" const std::uint64_t* lyraMonotonicAdd(std::uint64_t ticks, std::int64_t seconds, std::int64_t nanoseconds) {
    auto advanced = static_cast<Wide>(ticks) + nanosecondCount(seconds, nanoseconds);
    if (advanced < 0 || advanced > UINT64_MAX) return nullptr;
    auto* result = static_cast<std::uint64_t*>(lyraGcAllocAtomic(sizeof(std::uint64_t)));
    *result = static_cast<std::uint64_t>(advanced);
    return result;
}

extern "C" std::uint64_t lyraMonotonicTicks(const std::uint64_t* value) { return *value; }

extern "C" const Timestamp* lyraMonotonicDifference(std::uint64_t ticks, std::uint64_t earlier) {
    return durationValue(static_cast<Wide>(ticks) - earlier);
}

extern "C" std::int64_t lyraMonotonicDeadlineMs(std::uint64_t ticks) {
    return static_cast<std::int64_t>(ticks / 1000000 + (ticks % 1000000 != 0));
}

extern "C" std::uint8_t lyraTimeValid(const Timestamp* value) { return value != nullptr; }
extern "C" std::int64_t lyraTimeSeconds(const Timestamp* value) { return value->seconds; }
extern "C" std::int64_t lyraTimeNanoseconds(const Timestamp* value) { return value->nanoseconds; }
extern "C" std::int64_t lyraTimeOffset(const Timestamp* value) { return value->offsetMinutes; }

extern "C" std::int64_t lyraTimeLocalDate(std::int64_t seconds, std::int64_t offsetMinutes) {
    return packedDate(year_month_day{floor<days>(localTime(seconds, offsetMinutes))});
}

extern "C" const void* lyraTimeFormat(std::int64_t seconds, std::int64_t nanoseconds, std::int64_t offsetMinutes) {
    auto timestamp = localTime(seconds, offsetMinutes);
    auto boundary = floor<days>(timestamp);
    auto date = year_month_day{boundary};
    auto time = hh_mm_ss{timestamp - boundary};
    char text[64];
    auto size = std::snprintf(text, sizeof(text), "%04d-%02u-%02uT%02d:%02d:%02d",
        static_cast<int>(date.year()), static_cast<unsigned>(date.month()), static_cast<unsigned>(date.day()),
        static_cast<int>(time.hours().count()), static_cast<int>(time.minutes().count()), static_cast<int>(time.seconds().count()));
    if (nanoseconds != 0) {
        size += std::snprintf(text + size, sizeof(text) - size, ".%09d", static_cast<int>(nanoseconds));
        while (text[size - 1] == '0') --size;
    }
    if (offsetMinutes == 0) text[size++] = 'Z';
    else {
        auto magnitude = static_cast<int>(offsetMinutes < 0 ? -offsetMinutes : offsetMinutes);
        size += std::snprintf(text + size, sizeof(text) - size, "%c%02d:%02d", offsetMinutes < 0 ? '-' : '+', magnitude / 60, magnitude % 60);
    }
    return lyraStringFromBytes(text, size);
}

extern "C" const ZoneHandle* lyraTimeZoneParse(const void* content) {
    auto size = lyraStringLength(content);
    if (size > maxZoneBytes) return zoneHandle(nullptr, -1);
    return zoneHandle(parseZone({lyraStringBytes(content), size}), 0);
}

#ifdef _WIN32
const void* lyraTimeZoneLoadBundled(const void* value, std::string_view (*find)(std::string_view)) {
    std::string_view name{lyraStringBytes(value), lyraStringLength(value)};
    if (!zoneName(name)) return zoneHandle(nullptr, -2);
    auto bytes = find(name);
    return bytes.empty() ? zoneHandle(nullptr, -4) : zoneHandle(parseZone(bytes), 0);
}
#else
extern "C" const ZoneHandle* lyraTimeZoneLoad(const void* value) {
    std::string_view name{lyraStringBytes(value), lyraStringLength(value)};
    if (!zoneName(name)) return zoneHandle(nullptr, -2);
    auto fileName = std::string("/usr/share/zoneinfo/").append(name);
    auto file = std::unique_ptr<FILE, decltype(&std::fclose)>(std::fopen(fileName.c_str(), "rb"), std::fclose);
    if (!file) return zoneHandle(nullptr, errno == ENOENT || errno == ENOTDIR ? -4 : errno);
    std::string bytes(maxZoneBytes + 1, '\0');
    const auto size = std::fread(bytes.data(), 1, bytes.size(), file.get());
    if (std::ferror(file.get())) return zoneHandle(nullptr, errno);
    if (size > maxZoneBytes) return zoneHandle(nullptr, -1);
    return zoneHandle(parseZone(std::string_view(bytes.data(), size)), 0);
}
#endif

extern "C" const ZoneHandle* lyraTimeZoneFixed(std::int64_t offset, const void* label) {
    if (offset < -86399 || offset > 86399) return zoneHandle(nullptr, -1);
    auto zone = std::make_unique<ZoneData>();
    zone->offsets.push_back(static_cast<int>(offset));
    zone->types.push_back({static_cast<int>(offset), false, std::string(lyraStringBytes(label), lyraStringLength(label))});
    return zoneHandle(std::move(zone), 0);
}

extern "C" std::int64_t lyraTimeZoneStatus(const ZoneHandle* zone) { return zone->status; }

extern "C" const LocalZoneTime* lyraTimeZoneAt(const ZoneHandle* zone, std::int64_t utc, std::int64_t nanos) {
    if (!lyraInstantValid(utc, nanos)) return nullptr;
    const auto& type = zone->data->at(utc);
    auto time = sys_seconds{seconds{utc + type.offset}};
    auto date = floor<days>(time);
    auto civil = year_month_day{date};
    if (civil.year() < year{1} || civil.year() > year{9999}) return nullptr;
    const auto offset = type.offset;
    const auto daylight = type.daylight;
    auto* abbreviation = lyraStringFromBytes(type.abbreviation.data(), type.abbreviation.size());
    lyraRuntime::GcNativeRoots keep(abbreviation);
    lyraGcKeepAlive(zone);
    auto* result = lyraGcAllocTyped<LocalZoneTime, offsetof(LocalZoneTime, abbreviation)>();
    *result = {packedDate(civil), duration_cast<nanoseconds>(time - date).count() + nanos, offset, daylight, abbreviation};
    return result;
}

extern "C" const ZoneCandidates* lyraTimeZoneResolve(const ZoneHandle* zone, std::int64_t date, std::int64_t time) {
    const auto civil = unpackDate(date);
    if (!civil.ok() || civil.year() < year{1} || civil.year() > year{9999} || !lyraTimeOfDayValid(time)) {
        auto* result = ::new (lyraGcAllocAtomic(sizeof(ZoneCandidates))) ZoneCandidates{};
        result->status = 1;
        return result;
    }
    auto local = duration_cast<seconds>(sys_days{civil}.time_since_epoch()).count() + time / secondNanos;
    auto* result = ::new (lyraGcAllocAtomic(sizeof(ZoneCandidates))) ZoneCandidates{};
    for (auto offset = zone->data->offsets.rbegin(); offset != zone->data->offsets.rend(); ++offset) {
        const auto utc = local - *offset;
        if (zone->data->at(utc).offset == *offset && lyraInstantValid(utc, 0)) result->seconds[result->count++] = utc;
    }
    lyraGcKeepAlive(zone);
    return result;
}

extern "C" std::int64_t lyraTimeZoneDate(const LocalZoneTime* time) { return time->date; }
extern "C" std::int64_t lyraTimeZoneClock(const LocalZoneTime* time) { return time->time; }
extern "C" std::int64_t lyraTimeZoneOffset(const LocalZoneTime* time) { return time->offset; }
extern "C" std::uint8_t lyraTimeZoneDaylight(const LocalZoneTime* time) { return time->daylight; }
extern "C" const void* lyraTimeZoneAbbreviation(const LocalZoneTime* time) { return time->abbreviation; }
extern "C" std::int64_t lyraTimeZoneCandidateCount(const ZoneCandidates* result) { return result->count; }
extern "C" std::int64_t lyraTimeZoneResolutionStatus(const ZoneCandidates* result) { return result->status; }
extern "C" std::int64_t lyraTimeZoneCandidate(const ZoneCandidates* result, std::int64_t index) { return result->seconds[index]; }
