#include <launcher/launcher.hpp>

#include <expected>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace
{

int g_failures = 0;

struct TestCaseEntry
{
    const char* name;
    void (*fn)();
};

std::vector<TestCaseEntry>& registry()
{
    static std::vector<TestCaseEntry> entries;
    return entries;
}

struct Registrar
{
    Registrar(const char* name, void (*fn)())
    {
        registry().push_back({name, fn});
    }
};

void check_impl(bool cond, const char* expr, const char* file, int line)
{
    if (!cond)
    {
        ++g_failures;
        std::cerr << "CHECK FAILED at " << file << ":" << line << " : " << expr << "\n";
    }
}

#define TEST_CASE(name)                                                  \
    static void test_fn_##__LINE__();                                    \
    static Registrar test_reg_##__LINE__(name, &test_fn_##__LINE__);     \
    static void test_fn_##__LINE__()

#define LAUNCHER_CAT_IMPL(a, b) a##b
#define LAUNCHER_CAT(a, b) LAUNCHER_CAT_IMPL(a, b)
#undef TEST_CASE
#define TEST_CASE(name)                                                              \
    static void LAUNCHER_CAT(test_fn_, __LINE__)();                                  \
    static Registrar LAUNCHER_CAT(test_reg_, __LINE__)(                              \
        name, &LAUNCHER_CAT(test_fn_, __LINE__));                                    \
    static void LAUNCHER_CAT(test_fn_, __LINE__)()

#define CHECK(expr) check_impl(static_cast<bool>(expr), #expr, __FILE__, __LINE__)
#define CHECK_FALSE(expr) check_impl(!static_cast<bool>(expr), "!(" #expr ")", __FILE__, __LINE__)
#define REQUIRE(expr)                                                    \
    do                                                                   \
    {                                                                    \
        if (!static_cast<bool>(expr))                                    \
        {                                                                \
            ++g_failures;                                                \
            std::cerr << "REQUIRE FAILED at " << __FILE__ << ":" << __LINE__ \
                      << " : " << #expr << "\n";                         \
            return;                                                      \
        }                                                                \
    } while (false)

std::vector<std::string> g_events;

struct BigSvc
{
    char payload[4096]{};
};

static_assert(sizeof(launcher::Launcher<BigSvc>) <= 2 * sizeof(void*));
#if !defined(_MSC_VER) || defined(__clang__)
static_assert(sizeof(launcher::Launcher<BigSvc>) == sizeof(void*));
#endif

struct Unknown
{
};

struct WrongReturn
{
    static int build() { return 0; }
};

struct ExpectedIntReturn
{
    static std::expected<int, std::string> build() { return 1; }
};

struct NeedsUnknown
{
    static void build(Unknown&) {}
};

struct StrErrSvc
{
    static std::expected<void, std::string> build() { return {}; }
};

struct CodeErrSvc
{
    static std::expected<void, std::error_code> build() { return {}; }
};

struct MixedBuildDestroyErr
{
    static std::expected<void, std::string> build() { return {}; }
    static std::expected<void, int> destroy() { return {}; }
};

template <typename... Ts>
concept CanInstantiateLauncher = requires { typename launcher::Launcher<Ts...>; };

template <typename L, typename... Args>
concept CanConstructLauncher = std::constructible_from<L, Args...>;

template <typename... Args>
concept CanCtadLauncher = requires(Args&&... args) {
    launcher::Launcher(std::forward<Args>(args)...);
};

template <typename L, typename S>
concept CanLaunch = requires(L& l) { l.template launch<S>(); };

template <typename L, typename S>
concept CanDestroy = requires(L& l) { l.template destroy<S>(); };

template <typename L, typename S>
concept CanGet = requires(L& l) { l.template get<S>(); };

template <typename Arg>
concept CanHostOwn = requires(launcher::ServiceHost& h, Arg&& a) { h.own(std::forward<Arg>(a)); };

template <typename... Args>
concept CanMakeLauncher = requires(Args&&... args) {
    launcher::make_launcher(std::forward<Args>(args)...);
};

struct PlainDep
{
    int value = 7;
};

struct VoidStaticSvc
{
    static void build(const PlainDep& dep) noexcept
    {
        g_events.push_back("VoidStaticSvc.build:" + std::to_string(dep.value));
    }
    static void destroy() noexcept
    {
        g_events.push_back("VoidStaticSvc.destroy");
    }
};

struct VoidMemberSvc
{
    int id = 0;
    void build(PlainDep& dep)
    {
        dep.value += id;
        g_events.push_back("VoidMemberSvc.build:" + std::to_string(id));
    }
    void destroy()
    {
        g_events.push_back("VoidMemberSvc.destroy:" + std::to_string(id));
    }
};

struct ConstMemberSvc
{
    int tag = 99;
    void build() const noexcept
    {
        g_events.push_back("ConstMemberSvc.build:" + std::to_string(tag));
    }
    void destroy() const noexcept
    {
        g_events.push_back("ConstMemberSvc.destroy:" + std::to_string(tag));
    }
};

struct NonConstMemberSvc
{
    void build() {}
    void destroy() {}
};

// Static constraint checks
static_assert(!CanInstantiateLauncher<>);
static_assert(!CanInstantiateLauncher<PlainDep, PlainDep>);
static_assert(!CanInstantiateLauncher<PlainDep, PlainDep&>);
static_assert(!CanInstantiateLauncher<PlainDep&&>);
static_assert(!CanInstantiateLauncher<StrErrSvc, CodeErrSvc>);
static_assert(!CanInstantiateLauncher<MixedBuildDestroyErr>);

static_assert(CanConstructLauncher<launcher::Launcher<PlainDep>, PlainDep&>);
static_assert(!CanConstructLauncher<launcher::Launcher<PlainDep>, PlainDep>);
static_assert(!CanConstructLauncher<launcher::Launcher<PlainDep>, PlainDep&&>);
static_assert(!CanConstructLauncher<launcher::Launcher<const PlainDep>, PlainDep>);
static_assert(CanConstructLauncher<launcher::Launcher<const PlainDep>, PlainDep&>);
static_assert(!CanConstructLauncher<launcher::Launcher<PlainDep>, const PlainDep&>);

static_assert(CanCtadLauncher<PlainDep&>);
static_assert(!CanCtadLauncher<PlainDep>);
static_assert(!CanCtadLauncher<PlainDep&, VoidStaticSvc>);

static_assert(!CanLaunch<launcher::Launcher<WrongReturn>, WrongReturn>);
static_assert(!CanLaunch<launcher::Launcher<ExpectedIntReturn>, ExpectedIntReturn>);
static_assert(!CanLaunch<launcher::Launcher<NeedsUnknown>, NeedsUnknown>);
static_assert(!CanLaunch<launcher::Launcher<PlainDep>, Unknown>);
static_assert(!CanDestroy<launcher::Launcher<PlainDep>, Unknown>);
static_assert(!CanGet<launcher::Launcher<PlainDep>, Unknown>);

static_assert(!CanLaunch<launcher::Launcher<const NonConstMemberSvc>, NonConstMemberSvc>);
static_assert(!CanDestroy<launcher::Launcher<const NonConstMemberSvc>, NonConstMemberSvc>);
static_assert(CanLaunch<launcher::Launcher<const ConstMemberSvc>, ConstMemberSvc>);
static_assert(CanDestroy<launcher::Launcher<const ConstMemberSvc>, ConstMemberSvc>);
static_assert(!CanLaunch<launcher::Launcher<const PlainDep, VoidMemberSvc>, VoidMemberSvc>);

static_assert(CanHostOwn<PlainDep>);
static_assert(!CanHostOwn<PlainDep&>);

static_assert(CanMakeLauncher<PlainDep&>);
static_assert(!CanMakeLauncher<PlainDep>);
static_assert(CanMakeLauncher<decltype(launcher::own(PlainDep{}))>);
static_assert(CanMakeLauncher<decltype(launcher::emplace<PlainDep>())>);
static_assert(!CanMakeLauncher<decltype(launcher::own(PlainDep{}))&>);
static_assert(!CanMakeLauncher<decltype(launcher::emplace<PlainDep>())&>);

template <typename Err>
struct LifecycleStub
{
    int id = 0;
    inline static int fail_build_id = -1;
    inline static int throw_build_id = -1;
    inline static int fail_destroy_id = -1;
    inline static int throw_destroy_id = -1;

    static void reset_hooks()
    {
        fail_build_id = throw_build_id = fail_destroy_id = throw_destroy_id = -1;
    }

    std::expected<void, Err> build()
    {
        g_events.push_back("build:" + std::to_string(id));
        if (throw_build_id == id)
            throw std::runtime_error("build threw");
        if (fail_build_id == id)
        {
            if constexpr (std::is_same_v<Err, std::error_code>)
                return std::unexpected(std::make_error_code(std::errc::invalid_argument));
            else
                return std::unexpected(Err{"build failed"});
        }
        return {};
    }

    std::expected<void, Err> destroy()
    {
        g_events.push_back("destroy:" + std::to_string(id));
        if (throw_destroy_id == id)
            throw std::runtime_error("destroy threw");
        if (fail_destroy_id == id)
        {
            if constexpr (std::is_same_v<Err, std::error_code>)
                return std::unexpected(std::make_error_code(std::errc::io_error));
            else
                return std::unexpected(Err{"destroy failed"});
        }
        return {};
    }
};

struct AStub : LifecycleStub<std::string>
{
    explicit AStub(int i = 0) { id = i; }
};

struct BStub : LifecycleStub<std::string>
{
    explicit BStub(int i = 1) { id = i; }
};

struct CStub : LifecycleStub<std::string>
{
    explicit CStub(int i = 2) { id = i; }
};

struct OnlyDestroy
{
    inline static int destroyed = 0;
    static void destroy() { ++destroyed; }
};

struct NonMovable
{
    int value = 0;
    int& dep_ref;
    std::string label;

    NonMovable(int v, int& dep, std::string l)
        : value(v), dep_ref(dep), label(std::move(l))
    {
        g_events.push_back("NonMovable.ctor:" + label);
    }
    NonMovable(const NonMovable&) = delete;
    NonMovable& operator=(const NonMovable&) = delete;
    NonMovable(NonMovable&&) = delete;
    NonMovable& operator=(NonMovable&&) = delete;

    ~NonMovable()
    {
        g_events.push_back("NonMovable.dtor:" + label);
    }

    std::expected<void, std::string> build()
    {
        value += dep_ref;
        g_events.push_back("NonMovable.build:" + label);
        return {};
    }

    std::expected<void, std::string> destroy()
    {
        g_events.push_back("NonMovable.destroy:" + label);
        return {};
    }
};

struct OrderedItemBase
{
    std::string name;
    bool built = false;

    explicit OrderedItemBase(std::string n, bool should_throw = false)
        : name(std::move(n))
    {
        if (should_throw)
        {
            g_events.push_back("ctor-throw:" + name);
            throw std::runtime_error("ctor threw");
        }
        g_events.push_back("ctor:" + name);
    }

    OrderedItemBase(OrderedItemBase&& other) noexcept
        : name(std::move(other.name)), built(other.built)
    {
        other.name.clear();
    }
    OrderedItemBase& operator=(OrderedItemBase&&) = delete;
    OrderedItemBase(const OrderedItemBase&) = delete;
    OrderedItemBase& operator=(const OrderedItemBase&) = delete;

    ~OrderedItemBase()
    {
        if (!name.empty())
            g_events.push_back("dtor:" + name);
    }

    std::expected<void, std::string> build()
    {
        built = true;
        g_events.push_back("build:" + name);
        return {};
    }

    std::expected<void, std::string> destroy()
    {
        g_events.push_back("destroy:" + name);
        return {};
    }
};

struct ItemOne : OrderedItemBase
{
    explicit ItemOne(bool should_throw = false) : OrderedItemBase("1", should_throw) {}
};
struct ItemTwo : OrderedItemBase
{
    explicit ItemTwo(bool should_throw = false) : OrderedItemBase("2", should_throw) {}
};
struct ItemThree : OrderedItemBase
{
    explicit ItemThree(bool should_throw = false) : OrderedItemBase("3", should_throw) {}
};

struct MoveOnlyArgConsumer
{
    std::unique_ptr<int> ptr;
    PlainDep& dep;

    MoveOnlyArgConsumer(std::unique_ptr<int> p, PlainDep& d)
        : ptr(std::move(p)), dep(d)
    {
    }
    MoveOnlyArgConsumer(MoveOnlyArgConsumer&&) = delete;

    void build()
    {
        dep.value += *ptr;
        g_events.push_back("MoveOnlyArgConsumer.build");
    }
    void destroy()
    {
        g_events.push_back("MoveOnlyArgConsumer.destroy");
    }
};

}  // namespace

TEST_CASE("pure lvalue Launcher: void and mixed expected services")
{
    g_events.clear();
    PlainDep dep{10};
    VoidStaticSvc s_svc;
    VoidMemberSvc m_svc{5};
    const ConstMemberSvc c_svc{42};

    {
        launcher::Launcher l(dep, s_svc, m_svc, c_svc);
        static_assert(std::is_same_v<decltype(l),
                      launcher::Launcher<PlainDep, VoidStaticSvc, VoidMemberSvc, const ConstMemberSvc>>);
        static_assert(std::is_void_v<typename decltype(l)::Error>);

        auto r = l.launch_all();
        CHECK(r.ok());
        CHECK(dep.value == 15);
        CHECK_FALSE(launcher::failed_by<VoidStaticSvc>(r));
        CHECK(&l.get<PlainDep>() == &dep);
        CHECK(&l.get<ConstMemberSvc>() == &c_svc);
        static_assert(std::is_same_v<decltype(l.get<ConstMemberSvc>()), const ConstMemberSvc&>);
    }

    CHECK((g_events == std::vector<std::string>{
        "VoidStaticSvc.build:10",
        "VoidMemberSvc.build:5",
        "ConstMemberSvc.build:42",
        "ConstMemberSvc.destroy:42",
        "VoidMemberSvc.destroy:5",
        "VoidStaticSvc.destroy",
    }));
}

TEST_CASE("mixed void and expected<void, error_code> error propagation")
{
    g_events.clear();
    using CodeSvc = LifecycleStub<std::error_code>;
    CodeSvc::reset_hooks();
    CodeSvc::fail_build_id = 1;

    PlainDep dep{3};
    VoidStaticSvc v_svc;
    CodeSvc c_svc{1};

    launcher::Launcher l(dep, v_svc, c_svc);
    static_assert(std::is_same_v<typename decltype(l)::Error, std::error_code>);
    auto r = l.launch_all();
    CHECK_FALSE(r.ok());
    CHECK(launcher::failed_by<CodeSvc>(r));
    CHECK_FALSE(launcher::failed_by<VoidStaticSvc>(r));
    CHECK(r.error() == std::make_error_code(std::errc::invalid_argument));
}

TEST_CASE("Launcher lifecycle: partial rollback, single-attempt destroy, move, relaunch")
{
    g_events.clear();
    LifecycleStub<std::string>::reset_hooks();

    // Partial rollback on throwing build
    {
        LifecycleStub<std::string>::throw_build_id = 1;
        AStub a{0};
        BStub b{1};
        CStub c{2};
        bool threw = false;
        try
        {
            launcher::Launcher l(a, b, c);
            (void)l.launch_all();
        }
        catch (const std::runtime_error&)
        {
            threw = true;
        }
        CHECK(threw);
        CHECK((g_events == std::vector<std::string>{"build:0", "build:1", "destroy:1", "destroy:0"}));
    }

    // Fail-fast destroy_all + destructor finishes remaining
    g_events.clear();
    LifecycleStub<std::string>::reset_hooks();
    LifecycleStub<std::string>::fail_destroy_id = 1;
    {
        AStub a{0};
        BStub b{1};
        CStub c{2};
        launcher::Launcher l(a, b, c);
        REQUIRE(l.launch_all().ok());
        g_events.clear();
        auto dr = l.destroy_all();
        CHECK_FALSE(dr.ok());
        CHECK(launcher::failed_by<BStub>(dr));
        CHECK(dr.error() == "destroy failed");
        CHECK((g_events == std::vector<std::string>{"destroy:2", "destroy:1"}));
    }
    CHECK((g_events == std::vector<std::string>{"destroy:2", "destroy:1", "destroy:0"}));

    // Relaunch restores cleanup
    g_events.clear();
    LifecycleStub<std::string>::reset_hooks();
    {
        AStub a{0};
        launcher::Launcher l(a);
        REQUIRE(l.launch_all().ok());
        REQUIRE(l.destroy_all().ok());
        REQUIRE(l.launch_all().ok());
    }
    CHECK((g_events == std::vector<std::string>{"build:0", "destroy:0", "build:0", "destroy:0"}));

    // Non-buildable destroyable moves cleanly
    OnlyDestroy::destroyed = 0;
    {
        OnlyDestroy od;
        std::optional<launcher::Launcher<OnlyDestroy>> dst;
        {
            launcher::Launcher src(od);
            dst.emplace(std::move(src));
        }
        CHECK(OnlyDestroy::destroyed == 0);
        dst.reset();
        CHECK(OnlyDestroy::destroyed == 1);
    }

    // Self move assignment keeps cleanup responsibility
    g_events.clear();
    {
        AStub a{0};
        launcher::Launcher l(a);
        REQUIRE(l.launch_all().ok());
        auto* alias = &l;
        l = std::move(*alias);
        CHECK((g_events == std::vector<std::string>{"build:0"}));
    }
    CHECK((g_events == std::vector<std::string>{"build:0", "destroy:0"}));
}

TEST_CASE("ServiceHost adapter: own, emplace non-movable, LIFO destruction, move")
{
    g_events.clear();
    int shared_dep = 100;

    {
        launcher::ServiceHost host;
        CHECK(host.empty());

        auto& one = host.own(ItemOne{});
        auto& nm = host.emplace<NonMovable>(23, shared_dep, "hosted");
        auto& two = host.own(ItemTwo{});
        CHECK(host.size() == 3);

        launcher::Launcher l(one, nm, two);
        REQUIRE(l.launch_all().ok());
        CHECK(nm.value == 123);
        CHECK(&l.get<NonMovable>() == &nm);
    }

    CHECK((g_events == std::vector<std::string>{
        "ctor:1",
        "NonMovable.ctor:hosted",
        "ctor:2",
        "build:1",
        "NonMovable.build:hosted",
        "build:2",
        "destroy:2",
        "NonMovable.destroy:hosted",
        "destroy:1",
        "dtor:2",
        "NonMovable.dtor:hosted",
        "dtor:1",
    }));

    // Exception in emplace leaves host unchanged
    g_events.clear();
    {
        launcher::ServiceHost host;
        (void)host.emplace<ItemOne>(false);
        bool threw = false;
        try
        {
            (void)host.emplace<ItemTwo>(true);
        }
        catch (const std::runtime_error&)
        {
            threw = true;
        }
        CHECK(threw);
        CHECK(host.size() == 1);
    }
    CHECK((g_events == std::vector<std::string>{"ctor:1", "ctor-throw:2", "dtor:1"}));

    // ServiceHost move assignment clears destination in LIFO order
    g_events.clear();
    {
        launcher::ServiceHost dst;
        (void)dst.emplace<ItemOne>();
        (void)dst.emplace<ItemTwo>();
        launcher::ServiceHost src;
        (void)src.emplace<ItemThree>();
        g_events.clear();

        dst = std::move(src);
        CHECK((g_events == std::vector<std::string>{"dtor:2", "dtor:1"}));
        CHECK(dst.size() == 1);
        CHECK(src.empty());
    }
    CHECK((g_events == std::vector<std::string>{"dtor:2", "dtor:1", "dtor:3"}));
}

TEST_CASE("ManagedLauncher / make_launcher: ordered construction, LIFO teardown, non-movable, move")
{
    g_events.clear();
    PlainDep dep{50};
    int extra = 5;

    {
        auto l = launcher::make_launcher(
            dep,
            launcher::emplace<ItemOne>(),
            launcher::emplace<NonMovable>(10, extra, "managed"),
            launcher::own(ItemTwo{}),
            launcher::emplace<MoveOnlyArgConsumer>(std::make_unique<int>(7), dep));

        const auto* nm_addr = &l.get<NonMovable>();
        REQUIRE(l.launch_all().ok());
        CHECK(l.get<NonMovable>().value == 15);
        CHECK(dep.value == 57);
        CHECK(&l.get<PlainDep>() == &dep);

        auto moved = std::move(l);
        CHECK(&moved.get<NonMovable>() == nm_addr);
        CHECK(&moved.get<PlainDep>() == &dep);
    }

    CHECK((g_events == std::vector<std::string>{
        "ctor:2",
        "ctor:1",
        "NonMovable.ctor:managed",
        "build:1",
        "NonMovable.build:managed",
        "build:2",
        "MoveOnlyArgConsumer.build",
        "MoveOnlyArgConsumer.destroy",
        "destroy:2",
        "NonMovable.destroy:managed",
        "destroy:1",
        "dtor:2",
        "NonMovable.dtor:managed",
        "dtor:1",
    }));

    // Strict left-to-right emplace order and reverse rollback when slot 3 throws
    g_events.clear();
    bool threw = false;
    try
    {
        auto l = launcher::make_launcher(
            launcher::emplace<ItemOne>(false),
            launcher::emplace<ItemTwo>(false),
            launcher::emplace<ItemThree>(true));
        (void)l;
    }
    catch (const std::runtime_error&)
    {
        threw = true;
    }
    CHECK(threw);
    CHECK((g_events == std::vector<std::string>{
        "ctor:1",
        "ctor:2",
        "ctor-throw:3",
        "dtor:2",
        "dtor:1",
    }));

    // Two ManagedLaunchers owning the same service type do not clobber each other
    g_events.clear();
    LifecycleStub<std::string>::reset_hooks();
    {
        auto make_pair = [](int tag)
        {
            return launcher::make_launcher(
                launcher::own(AStub{tag}),
                launcher::emplace<ItemOne>(false));
        };

        auto dst = make_pair(10);
        auto src = make_pair(20);
        const auto* src_a_addr = &src.get<AStub>();
        const auto* src_item_addr = &src.get<ItemOne>();

        REQUIRE(dst.launch_all().ok());
        REQUIRE(src.launch_all().ok());
        CHECK(dst.get<AStub>().id == 10);
        CHECK(src.get<AStub>().id == 20);
        g_events.clear();

        dst = std::move(src);
        CHECK(&dst.get<AStub>() == src_a_addr);
        CHECK(&dst.get<ItemOne>() == src_item_addr);
        CHECK(dst.get<AStub>().id == 20);
        CHECK((g_events == std::vector<std::string>{"destroy:1", "destroy:10", "dtor:1"}));

        g_events.clear();
        auto* alias = &dst;
        dst = std::move(*alias);
        CHECK(g_events.empty());
    }
    CHECK((g_events == std::vector<std::string>{"destroy:1", "destroy:20", "dtor:1"}));
}

int main()
{
    for (const auto& entry : registry())
    {
        entry.fn();
    }
    if (g_failures != 0)
    {
        std::cerr << g_failures << " assertion(s) failed across "
                  << registry().size() << " test case(s).\n";
        return 1;
    }
    std::cout << "All " << registry().size() << " standalone launcher test case(s) passed.\n";
    return 0;
}
