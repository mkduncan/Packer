// The transforms of the erasure code for one way to multiply. erasure_code.cpp
// includes this file once for each, inside a namespace that defines
//   V        a few neighbouring words of a line, with load, store and sum,
//   Factor   what they are multiplied by, made from a Word, and product(V, Factor);
// PACKER_TARGET names the instructions that the functions may use.

constexpr std::size_t kLanes = sizeof(V) / sizeof(Word);

// Four rows of blocks `h` rows apart, through two steps at once.
PACKER_TARGET void quad_to_coefficients(Line* rows, std::size_t h, Word low, Word high, Word top) noexcept {
    const Factor low_factor(low), high_factor(high), top_factor(top);
    for (Line* const end = rows + h; rows != end; ++rows) {
        for (std::size_t i = 0; i < kLineWords; i += kLanes) {
            V a = load(rows[0].w.data() + i), b = load(rows[h].w.data() + i);
            V c = load(rows[2 * h].w.data() + i), d = load(rows[3 * h].w.data() + i);
            b = sum(b, a);
            a = sum(a, product(b, low_factor));
            d = sum(d, c);
            c = sum(c, product(d, high_factor));
            c = sum(c, a);
            a = sum(a, product(c, top_factor));
            d = sum(d, b);
            b = sum(b, product(d, top_factor));
            store(rows[0].w.data() + i, a);
            store(rows[h].w.data() + i, b);
            store(rows[2 * h].w.data() + i, c);
            store(rows[3 * h].w.data() + i, d);
        }
    }
}

PACKER_TARGET void quad_to_values(Line* rows, std::size_t h, Word low, Word high, Word top) noexcept {
    const Factor low_factor(low), high_factor(high), top_factor(top);
    for (Line* const end = rows + h; rows != end; ++rows) {
        for (std::size_t i = 0; i < kLineWords; i += kLanes) {
            V a = load(rows[0].w.data() + i), b = load(rows[h].w.data() + i);
            V c = load(rows[2 * h].w.data() + i), d = load(rows[3 * h].w.data() + i);
            a = sum(a, product(c, top_factor));
            c = sum(c, a);
            b = sum(b, product(d, top_factor));
            d = sum(d, b);
            a = sum(a, product(b, low_factor));
            b = sum(b, a);
            c = sum(c, product(d, high_factor));
            d = sum(d, c);
            store(rows[0].w.data() + i, a);
            store(rows[h].w.data() + i, b);
            store(rows[2 * h].w.data() + i, c);
            store(rows[3 * h].w.data() + i, d);
        }
    }
}

// The step between rows 0 and 1, 2 and 3, and so on.
PACKER_TARGET void pairs(Line* rows, std::size_t count, std::uint64_t position, Step step) noexcept {
    Word at = point(position);
    for (std::size_t r = 0; r < count; r += 2) {
        const Factor factor(at);
        for (std::size_t i = 0; i < kLineWords; i += kLanes) {
            V a = load(rows[r].w.data() + i), b = load(rows[r + 1].w.data() + i);
            if (step == Step::coefficients) {
                b = sum(b, a);
                a = sum(a, product(b, factor));
            } else {
                a = sum(a, product(b, factor));
                b = sum(b, a);
            }
            store(rows[r].w.data() + i, a);
            store(rows[r + 1].w.data() + i, b);
        }
        at ^= next_point(r / 2, 1);
    }
}

// Two steps on every block of 4 * 2^log of the `count` rows.
PACKER_TARGET void quads(Line* rows, std::size_t count, unsigned log, std::uint64_t position,
                         Step step) noexcept {
    const std::size_t h = std::size_t{1} << log;
    Word low = point(position >> log), top = point(position >> (log + 1));
    for (std::size_t block = 0; (block * 4) << log < count; ++block) {
        Line* const first = rows + ((block * 4) << log);
        if (step == Step::coefficients)
            quad_to_coefficients(first, h, low, low ^ kBasis[1], top);
        else
            quad_to_values(first, h, low, low ^ kBasis[1], top);
        low ^= next_point(block, 2);
        top ^= next_point(block, 1);
    }
}

// Rows that fit into the first cache go through all their steps before the next ones.
PACKER_TARGET void transform(Line* rows, unsigned log, std::uint64_t position, Step step) noexcept {
    constexpr unsigned kCached = 8;
    const std::size_t count = std::size_t{1} << log;
    if (log > kCached) {
        const std::size_t quarter = count / 4;
        if (step == Step::values)
            quads(rows, count, log - 2, position, step);
        for (std::size_t q = 0; q < 4; ++q)
            transform(rows + q * quarter, log - 2, position + q * quarter, step);
        if (step == Step::coefficients)
            quads(rows, count, log - 2, position, step);
        return;
    }
    const unsigned odd = log % 2;
    if (step == Step::coefficients) {
        if (odd)
            pairs(rows, count, position, step);
        for (unsigned l = odd; l < log; l += 2)
            quads(rows, count, l, position, step);
    } else {
        for (unsigned l = log; l > odd;)
            quads(rows, count, l -= 2, position, step);
        if (odd)
            pairs(rows, count, position, step);
    }
}

PACKER_TARGET void scale(Line* rows, std::size_t count, Word factor) noexcept {
    const Factor f(factor);
    for (std::size_t r = 0; r < count; ++r)
        for (std::size_t i = 0; i < kLineWords; i += kLanes)
            store(rows[r].w.data() + i, product(load(rows[r].w.data() + i), f));
}

constexpr Kernel kKernel{transform, scale};
