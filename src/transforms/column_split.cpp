// Tables by columns (D-0103): the fields of delimited text, and the values of
// JSON that has its records in lines. Each line is a record of a shape, the text
// around its cells, and the cells of a column are stored one after the other. A
// line that has no such shape is stored as it is.
#include "core/serialize.hpp"
#include "registry/method_ids.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace packer::transforms {
namespace {

constexpr std::size_t kMinFile = std::size_t{32} << 10; // smaller ones share a block with others like them
constexpr std::size_t kSample = std::size_t{64} << 10;  // bytes that show whether there are columns
constexpr std::size_t kMinRecords = 8;
constexpr std::size_t kMaxColumns = 4096;
constexpr std::size_t kMaxShapes = 1024;
constexpr std::size_t kMaxCells = 4096;   // of a record
constexpr std::size_t kMaxPlaces = 16384; // objects and arrays with different keys above them

// Parameters.
constexpr std::uint8_t kCrLf = 0x01;    // line ends are CR LF
constexpr std::uint8_t kOpenEnd = 0x02; // the last record has no line end
constexpr std::uint8_t kQuotes = 0x04;  // a cell in quotes may hold line ends
constexpr std::uint8_t kKnownFlags = kCrLf | kOpenEnd | kQuotes;

struct Cell {
    std::size_t at = 0, size = 0;
};

struct Record {
    std::vector<Cell> cells{};
    Bytes shape{};       // the record with a zero byte for each cell; unused for delimited text
    std::size_t end = 0; // its line end, or the end of the input
};

std::size_t line_end(ByteSpan in, std::size_t at) {
    if (at == in.size())
        return at;
    const auto* p = static_cast<const std::uint8_t*>(std::memchr(in.data() + at, '\n', in.size() - at));
    return p ? static_cast<std::size_t>(p - in.data()) : in.size();
}

// The place after the quotes that begin at `at`; two inside stand for one.
std::optional<std::size_t> after_quotes(ByteSpan in, std::size_t at) {
    for (std::size_t p = at + 1; p < in.size(); p += 2) {
        const auto* q = static_cast<const std::uint8_t*>(std::memchr(in.data() + p, '"', in.size() - p));
        if (!q)
            break;
        p = static_cast<std::size_t>(q - in.data());
        if (p + 1 == in.size() || in[p + 1] != '"')
            return p + 1;
    }
    return std::nullopt;
}

// The record of delimited text at `at`. False when it has more than `most`
// fields or no end.
bool read_fields(ByteSpan in, std::size_t at, std::uint8_t delimiter, std::size_t most, Record& r) {
    r.cells.clear();
    for (std::size_t p = at;; ++p) {
        const std::size_t begin = p;
        if (p < in.size() && in[p] == '"') {
            const auto q = after_quotes(in, p);
            if (!q)
                return false;
            p = *q;
        }
        while (p < in.size() && in[p] != delimiter && in[p] != '\n')
            ++p;
        if (r.cells.size() == most)
            return false;
        r.cells.push_back({begin, p - begin});
        if (p == in.size() || in[p] == '\n') {
            r.end = p;
            return true;
        }
    }
}

bool is_space(std::uint8_t c) {
    return c == ' ' || c == '\t';
}

bool is_number(std::uint8_t c) {
    return (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '+' || c == 'e' || c == 'E';
}

// The place after the JSON string that begins at `at` and ends before `end`.
std::optional<std::size_t> after_string(ByteSpan in, std::size_t at, std::size_t end) {
    for (std::size_t p = at + 1; p < end; ++p) {
        if (in[p] == '\\')
            ++p;
        else if (in[p] == '"')
            return p + 1;
    }
    return std::nullopt;
}

// The line at `at`, which ends at `end`, as JSON: strings that are no keys,
// numbers, and words are its cells. It need not be valid.
bool read_json(ByteSpan in, std::size_t at, std::size_t end, Record& r) {
    r.cells.clear();
    r.shape.clear();
    for (std::size_t p = at; p < end;) {
        const std::uint8_t c = in[p];
        std::size_t q = p + 1;
        bool cell = true;
        if (c == '"') {
            const auto s = after_string(in, p, end);
            if (!s)
                return false;
            std::size_t next = q = *s;
            while (next < end && is_space(in[next]))
                ++next;
            if (next < end && in[next] == ':') {
                cell = false;
                q = next + 1;
            }
        } else if (is_number(c) && c != 'e' && c != 'E') {
            while (q < end && is_number(in[q]))
                ++q;
            if (q < end && ((in[q] | 0x20) >= 'a' && (in[q] | 0x20) <= 'z')) // 0x41 is of a program
                return false;
        } else if (c >= 'a' && c <= 'z') {
            while (q < end && in[q] >= 'a' && in[q] <= 'z')
                ++q;
        } else {
            cell = false;
        }
        if (cell) {
            if (r.cells.size() == kMaxCells)
                return false;
            r.cells.push_back({p, q - p});
            r.shape.push_back(0);
        } else {
            const ByteSpan text = in.subspan(p, q - p);
            if (std::memchr(text.data(), 0, text.size()))
                return false;
            r.shape.insert(r.shape.end(), text.begin(), text.end());
        }
        p = q;
    }
    return true;
}

struct Shape {
    Bytes text; // with a zero byte for each cell
    std::vector<std::uint32_t> columns{};
};

// The objects and arrays of JSON records, and the columns in them, each by the
// number of the object or array around it and by its key there.
struct Places {
    using Numbers = std::map<std::pair<std::uint32_t, std::string>, std::uint32_t>;
    static constexpr std::uint32_t kRecord = 0, kArray = 1; // no place yet, and a record that is an array
    Numbers inner{{{kRecord, "["}, kArray}};
    Numbers columns{};
    bool full() const { return inner.size() > kMaxPlaces || columns.size() > kMaxColumns; }
};

// The column of each cell of a JSON record. Cells with the same keys above them
// share one, and so do all items of an array, but not those of a record that is
// an array. Incomplete when `places` is full.
std::vector<std::uint32_t> columns_of(ByteSpan shape, Places& places) {
    std::vector<std::uint32_t> out, open;
    std::uint32_t place = Places::kRecord;
    std::string key;
    std::size_t item = 0;
    for (std::size_t p = 0; p < shape.size() && !places.full(); ++p) {
        const std::uint8_t c = shape[p];
        if (c == '"') {
            const std::size_t q = after_string(shape, p, shape.size()).value_or(shape.size());
            key.assign(shape.begin() + static_cast<std::ptrdiff_t>(p),
                       shape.begin() + static_cast<std::ptrdiff_t>(q));
            p = q - 1;
        } else if (c == '{' || c == '[') {
            open.push_back(place);
            key += static_cast<char>(c);
            place =
                places.inner.try_emplace({place, key}, static_cast<std::uint32_t>(places.inner.size() + 1))
                    .first->second;
            key.clear();
        } else if (c == '}' || c == ']') {
            if (!open.empty()) {
                place = open.back();
                open.pop_back();
            }
            key.clear();
        } else if (c == ',') {
            key = place == Places::kArray ? std::to_string(++item) : std::string();
        } else if (c == 0) {
            out.push_back(
                places.columns.try_emplace({place, key}, static_cast<std::uint32_t>(places.columns.size()))
                    .first->second);
        }
    }
    return out;
}

struct Table {
    std::uint8_t delimiter = 0; // 0: JSON
    std::size_t columns = 0;
};

// What the first lines of a text are. The last one does not count when it has no
// end: the text may be longer.
std::optional<Table> find_table(ByteSpan text) {
    const ByteSpan head = text.first(std::min(text.size(), kSample));
    const auto first = std::ranges::find_if(head, [](std::uint8_t c) { return !is_space(c); });
    if (first == head.end())
        return std::nullopt;
    Record r;
    if (*first == '{' || *first == '[') {
        std::unordered_set<std::string> shapes;
        std::size_t lines = 0, with_cells = 0;
        for (std::size_t at = 0, end = 0; (end = line_end(head, at)) < head.size(); at = end + 1) {
            ++lines;
            if (read_json(head, at, end, r) && !r.cells.empty()) {
                ++with_cells;
                shapes.emplace(r.shape.begin(), r.shape.end());
            }
        }
        if (with_cells >= kMinRecords && with_cells * 2 >= lines && shapes.size() * 2 <= with_cells)
            return Table{};
        return std::nullopt;
    }
    std::optional<Table> best;
    for (const char d : {',', '\t', ';', '|'}) {
        std::map<std::size_t, std::size_t> counts;
        std::size_t records = 0;
        for (std::size_t at = 0; at < head.size(); at = r.end + 1) {
            const bool regular = read_fields(head, at, static_cast<std::uint8_t>(d), kMaxColumns, r);
            if (!regular)
                r.end = line_end(head, at);
            if (r.end == head.size())
                break;
            ++records;
            if (regular)
                ++counts[r.cells.size()];
        }
        for (const auto& [columns, n] : counts)
            if (columns >= 2 && n >= kMinRecords && n * 10 >= records * 9 &&
                (!best || columns > best->columns))
                best = Table{static_cast<std::uint8_t>(d), columns};
    }
    return best;
}

// Shapes and records as they are stored.
void put_shape(Writer& w, const Shape& s) {
    w.varint(s.columns.size());
    auto from = s.text.begin();
    for (std::size_t i = 0;; ++i) {
        const auto to = std::find(from, s.text.end(), std::uint8_t{0});
        w.bytes(ByteSpan(from, to));
        if (to == s.text.end())
            break;
        w.varint(s.columns[i]);
        from = to + 1;
    }
}

class Splitter {
public:
    Splitter(ByteSpan in, Table table, bool crlf) : in_(in), table_(table), crlf_(crlf) {
        if (table_.delimiter == 0)
            return;
        Shape s;
        s.text.assign(table_.columns * 2 - 1, table_.delimiter);
        for (std::uint32_t i = 0; i < table_.columns; ++i) {
            s.text[i * std::size_t{2}] = 0;
            s.columns.push_back(i);
        }
        shapes_.push_back(std::move(s));
        columns_.resize(table_.columns);
    }

    // False when some line ends are not CR LF, and with an expired deadline.
    bool run(const TransformContext& ctx) {
        Record r;
        for (std::size_t at = 0; at < in_.size(); at = r.end + 1) {
            if (records_++ % 4096 == 0 && ctx.expired())
                return false;
            std::size_t shape = 0;
            if (table_.delimiter != 0) {
                if (read_fields(in_, at, table_.delimiter, table_.columns, r) &&
                    r.cells.size() == table_.columns)
                    shape = 1;
            } else if (const std::size_t end = line_end(in_, at);
                       read_json(in_, at, before_end(at, end), r)) {
                r.end = end;
                shape = shape_of(r.shape);
            }
            if (shape == 0)
                r.end = line_end(in_, at);
            const std::size_t end = before_end(at, r.end);
            if (crlf_ && r.end < in_.size() && end == r.end)
                return false;
            add(shape);
            if (shape == 0) {
                put(rest_, {at, end - at});
                continue;
            }
            if (table_.delimiter != 0)
                r.cells.back().size -= r.end - end;
            const auto& columns = shapes_[shape - 1].columns;
            for (std::size_t i = 0; i < r.cells.size(); ++i) {
                const Cell c = r.cells[i];
                if (table_.delimiter != 0 && !quotes_ && c.size > 0 && in_[c.at] == '"')
                    quotes_ = std::memchr(in_.data() + c.at, '\n', c.size) != nullptr;
                put(columns_[columns[i]], c);
            }
            cells_ += r.cells.size();
        }
        return true;
    }

    // Nothing when too much of the text has no columns.
    std::optional<TransformOutput> finish() {
        if (records_ < kMinRecords || cells_ == 0 || rest_.size() > in_.size() / 4)
            return std::nullopt;
        add(shapes_.size() + 1); // writes the last run
        Writer layout;
        layout.varint(columns_.size());
        std::size_t total = 0;
        for (const Bytes& c : columns_) {
            layout.varint(c.size());
            total += c.size();
        }
        layout.varint(shapes_.size());
        for (const Shape& s : shapes_)
            put_shape(layout, s);
        layout.raw(runs_.data());
        Bytes all;
        all.reserve(total);
        for (Bytes& c : columns_) {
            all.insert(all.end(), c.begin(), c.end());
            c = Bytes{};
        }
        TransformOutput out;
        out.params = {static_cast<std::uint8_t>((crlf_ ? kCrLf : 0) | (in_.back() != '\n' ? kOpenEnd : 0) |
                                                (quotes_ ? kQuotes : 0))};
        out.note = std::format("{} lines, {} cells in {} columns", records_, cells_, columns_.size());
        out.parts.push_back(layout.take());
        out.parts.push_back(std::move(all));
        if (!rest_.empty())
            out.parts.push_back(std::move(rest_));
        out.terminal_parts = true;
        out.measure_parts = true;
        out.columns = 1;
        return out;
    }

private:
    // Where the text of a record ends whose line end is at `end`.
    std::size_t before_end(std::size_t at, std::size_t end) const {
        return end - (crlf_ && end < in_.size() && end > at && in_[end - 1] == '\r' ? 1 : 0);
    }

    void put(Bytes& out, Cell c) const {
        const auto from = in_.begin() + static_cast<std::ptrdiff_t>(c.at);
        out.insert(out.end(), from, from + static_cast<std::ptrdiff_t>(c.size));
        out.push_back('\n');
    }

    // Its number, from 1; 0 when there are too many.
    std::size_t shape_of(const Bytes& text) {
        if (last_ != 0 && shapes_[last_ - 1].text == text)
            return last_;
        const std::string_view key(reinterpret_cast<const char*>(text.data()), text.size());
        if (const auto it = known_.find(std::string(key)); it != known_.end())
            return last_ = it->second;
        if (shapes_.size() == kMaxShapes || places_.full())
            return 0;
        Shape s{text, columns_of(text, places_)};
        if (places_.full())
            return 0;
        columns_.resize(places_.columns.size());
        shapes_.push_back(std::move(s));
        last_ = shapes_.size();
        known_.emplace(key, last_);
        return last_;
    }

    void add(std::size_t shape) {
        if (run_ > 0 && shape == run_shape_) {
            ++run_;
            return;
        }
        if (run_ > 0) {
            runs_.varint(run_shape_);
            runs_.varint(run_);
        }
        run_shape_ = shape;
        run_ = 1;
    }

    ByteSpan in_;
    Table table_;
    bool crlf_ = false, quotes_ = false;
    std::vector<Shape> shapes_{};
    std::unordered_map<std::string, std::size_t> known_{};
    std::size_t last_ = 0;
    Places places_{};
    std::vector<Bytes> columns_{};
    Bytes rest_{};
    Writer runs_{};
    std::size_t run_shape_ = 0, run_ = 0, records_ = 0, cells_ = 0;
};

class ColumnSplit final : public StreamTransform {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = [] {
            MethodInfo m;
            m.id = method_id::column_split;
            m.version = 1;
            m.kind = MethodKind::transform;
            m.key = "column-split";
            m.display_name = "Tables by columns";
            m.family = "structural decomposition: layout plus columns";
            m.license = "LicenseRef-Packer-First-Party";
            m.tier = Tier::core;
            m.speed_note = "one pass over the text in each direction";
            m.memory_note = "whole stream in memory: input and columns, forward the columns twice";
            m.suitable_for = "CSV and other delimited text, and JSON with a record in each line, from 32 KiB";
            m.decoder_note = "writes the cells back into their lines; layout in docs/format/methods.md";
            m.whole_buffer = true;
            m.safe_for_untrusted = true;
            m.pinned_encoder = false;
            m.stable_public_format = true;
            m.max_input = 256ull << 20;
            return m;
        }();
        return i;
    }

    Result<std::optional<TransformOutput>> forward(ByteSpan input,
                                                   const TransformContext& ctx) const override {
        if (input.size() > info().max_input ||
            (ctx.max_expansion && input.size() + input.size() / 4 > ctx.max_expansion))
            return std::optional<TransformOutput>{};
        const auto table = find_table(input);
        if (!table)
            return std::optional<TransformOutput>{};
        const std::size_t first = line_end(input, 0);
        for (const bool crlf : {true, false}) {
            if (crlf && (first == 0 || first == input.size() || input[first - 1] != '\r'))
                continue;
            Splitter s(input, *table, crlf);
            if (s.run(ctx))
                return s.finish();
            if (ctx.stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
        }
        return std::optional<TransformOutput>{};
    }

    Result<Bytes> inverse(std::span<const ByteSpan> parts, ByteSpan params, std::uint64_t expected_size,
                          const TransformContext& ctx) const override {
        auto corrupt = [](const std::string& what) {
            return make_error(ErrorCode::corrupt, "column-split: " + what);
        };
        Reader p(params, "column-split parameters");
        PACKER_TRY_ASSIGN(const std::uint8_t flags, p.u8());
        PACKER_TRY_STATUS(p.expect_end());
        if ((flags & ~kKnownFlags) != 0)
            return corrupt("unknown flags");
        if (parts.size() != 2 && parts.size() != 3)
            return corrupt("part count");

        Reader layout(parts[0], "column-split layout");
        PACKER_TRY_ASSIGN(const std::uint64_t columns, layout.varint_max(kMaxColumns, "column count"));
        std::vector<ByteSpan> left;
        ByteSpan text = parts[1];
        for (std::uint64_t i = 0; i < columns; ++i) {
            PACKER_TRY_ASSIGN(const std::uint64_t size, layout.varint_max(text.size(), "column size"));
            left.push_back(text.first(static_cast<std::size_t>(size)));
            text = text.subspan(static_cast<std::size_t>(size));
        }
        if (!text.empty())
            return corrupt("cells without a column");
        struct Slot {
            std::size_t column = 0;
            ByteSpan after;
        };
        struct Stored {
            ByteSpan before;
            std::vector<Slot> slots{};
        };
        std::vector<Stored> shapes;
        PACKER_TRY_ASSIGN(const std::uint64_t count, layout.varint_max(kMaxShapes, "shape count"));
        for (std::uint64_t i = 0; i < count; ++i) {
            Stored s;
            PACKER_TRY_ASSIGN(const std::uint64_t cells, layout.varint_max(kMaxCells, "cell count"));
            PACKER_TRY_ASSIGN(s.before, layout.bytes(parts[0].size()));
            for (std::uint64_t k = 0; k < cells; ++k) {
                Slot slot;
                PACKER_TRY_ASSIGN(slot.column, layout.varint_max(kMaxColumns, "column"));
                if (slot.column >= columns)
                    return corrupt("no such column");
                PACKER_TRY_ASSIGN(slot.after, layout.bytes(parts[0].size()));
                s.slots.push_back(slot);
            }
            shapes.push_back(std::move(s));
        }

        const std::string_view end = (flags & kCrLf) != 0 ? "\r\n" : "\n";
        const std::uint64_t most = expected_size + end.size(); // the last line end may be taken back
        ByteSpan rest = parts.size() == 3 ? parts[2] : ByteSpan{};
        Bytes out;
        out.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(most, 1ull << 30)));
        auto put = [&](ByteSpan b) {
            if (b.size() > most - out.size())
                return false;
            out.insert(out.end(), b.begin(), b.end());
            return true;
        };
        // The next cell of a column, or the next line of the rest.
        auto next = [&](ByteSpan& from, bool quotes) -> std::optional<ByteSpan> {
            std::size_t at = 0;
            if (quotes && !from.empty() && from[0] == '"') {
                const auto q = after_quotes(from, 0);
                if (!q)
                    return std::nullopt;
                at = *q;
            }
            at = line_end(from, at);
            if (at == from.size())
                return std::nullopt;
            const ByteSpan cell = from.first(at);
            from = from.subspan(at + 1);
            return cell;
        };
        std::uint64_t records = 0;
        while (layout.remaining() > 0) {
            PACKER_TRY_ASSIGN(const std::uint64_t shape, layout.varint_max(count, "shape"));
            PACKER_TRY_ASSIGN(const std::uint64_t run, layout.varint());
            if (run == 0)
                return corrupt("empty run");
            for (std::uint64_t i = 0; i < run; ++i) {
                if (records++ % 4096 == 0 && ctx.stop.stop_requested())
                    return make_error(ErrorCode::cancelled, "cancelled");
                bool fits = true;
                if (shape == 0) {
                    const auto line = next(rest, false);
                    if (!line)
                        return corrupt("lines are missing");
                    fits = put(*line);
                } else {
                    const Stored& s = shapes[static_cast<std::size_t>(shape - 1)];
                    fits = put(s.before);
                    for (const Slot& slot : s.slots) {
                        const auto cell = next(left[slot.column], (flags & kQuotes) != 0);
                        if (!cell)
                            return corrupt("cells are missing");
                        fits = fits && put(*cell) && put(slot.after);
                    }
                }
                if (!fits || !put(as_bytes(end)))
                    return corrupt("rebuilt size exceeds the recorded size");
            }
        }
        if (!rest.empty() || std::ranges::any_of(left, [](ByteSpan c) { return !c.empty(); }))
            return corrupt("unused cells or lines");
        if ((flags & kOpenEnd) != 0) {
            if (out.empty())
                return corrupt("no line");
            out.resize(out.size() - end.size());
        }
        if (out.size() != expected_size)
            return corrupt("output size differs from the recorded size");
        return out;
    }
};

} // namespace

bool has_columns(ByteSpan head, std::uint64_t file_size) {
    return file_size >= kMinFile && find_table(head).has_value();
}

const StreamTransform& column_split() {
    static const ColumnSplit t;
    return t;
}

} // namespace packer::transforms
