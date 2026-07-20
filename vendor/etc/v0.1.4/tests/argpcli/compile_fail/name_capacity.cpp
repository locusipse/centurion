import etc.argpcli;

// A name longer than its fixed_string capacity records an overflow. Asserting
// that no overflow occurred must fail compilation, proving capacity exhaustion
// is a hard error rather than a silent truncation.
constexpr etc::argpcli::fixed_string<4> name{"toolongname"};

static_assert(!name.overflow_, "argpcli name-path: name exceeds fixed_string capacity");
