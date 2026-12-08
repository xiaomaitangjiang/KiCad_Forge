// Launcher 单元测试（doctest）：纯左值核心、成员/静态 build/destroy、void + Result 混合、
// ServiceHost 适配器、make_launcher / ManagedLauncher 适配器、依赖注入与 fail-fast
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <launcher/launcher.hpp>
#include "util/error.h"

#include <string>
#include <type_traits>
#include <vector>

using launcher::Launcher;
using launcher::ServiceHost;
using launcher::emplace;
using launcher::failed_by;
using launcher::make_launcher;
using launcher::own;
using Result = kforge::util::Result<void>;

namespace
{

std::vector<std::string> events;

// ---- 桩类型（无需继承任何基类） ----

struct Db
{
    int conn = 1;
};

struct Logger
{
    int level = 2;
};

struct HttpServer
{
    inline static const Db* db_seen = nullptr;
    static Result build(Db& db)
    {
        db_seen = &db;
        events.push_back("HttpServer.build");
        return {};
    }
};

struct Pipeline
{
    inline static const HttpServer* http_seen = nullptr;
    inline static const Db* db_seen = nullptr;
    static Result build(HttpServer& http, Db& db)
    {
        http_seen = &http;
        db_seen = &db;
        events.push_back("Pipeline.build");
        return {};
    }
};

struct MemberSvc
{
    int port = 8080;
    bool running = false;
    int seen_conn = 0;

    Result build(const Db& db)
    {
        seen_conn = db.conn;
        running = true;
        events.push_back("MemberSvc.build");
        return {};
    }

    Result destroy()
    {
        running = false;
        events.push_back("MemberSvc.destroy");
        return {};
    }
};

struct VoidSvc
{
    bool started = false;
    void build()
    {
        started = true;
        events.push_back("VoidSvc.build");
    }
    void destroy()
    {
        started = false;
        events.push_back("VoidSvc.destroy");
    }
};

struct NonMovableSvc
{
    int id = 0;
    bool active = false;
    explicit NonMovableSvc(int i) : id(i) {}
    NonMovableSvc(const NonMovableSvc&) = delete;
    NonMovableSvc& operator=(const NonMovableSvc&) = delete;
    NonMovableSvc(NonMovableSvc&&) = delete;
    NonMovableSvc& operator=(NonMovableSvc&&) = delete;

    Result build(Db& db)
    {
        active = db.conn > 0;
        events.push_back("NonMovableSvc.build:" + std::to_string(id));
        return {};
    }
    Result destroy()
    {
        active = false;
        events.push_back("NonMovableSvc.destroy:" + std::to_string(id));
        return {};
    }
};

struct FailsBuild
{
    static Result build()
    {
        events.push_back("FailsBuild.build");
        return std::unexpected(
            kforge::util::Error::make<kforge::util::Error::Kind::ServiceError>("boom"));
    }
};

struct Untouched
{
    static Result build()
    {
        events.push_back("Untouched.build");
        return {};
    }
};

struct BigSvc
{
    char payload[4096]{};
};

static_assert(sizeof(Launcher<BigSvc>) <= 2 * sizeof(void*),
              "slot footprint fixed regardless of service size");
#if !defined(_MSC_VER) || defined(__clang__)
static_assert(sizeof(Launcher<BigSvc>) == sizeof(void*),
              "pure lvalue slot footprint is one pointer width");
#endif

// 编译期拒绝裸右值
static_assert(std::constructible_from<Launcher<Db>, Db&>);
static_assert(!std::constructible_from<Launcher<Db>, Db>);
static_assert(!std::constructible_from<Launcher<Db>, Db&&>);

struct RawDep
{
    int n = 7;
};

struct ManagedA
{
    static Result destroy()
    {
        events.push_back("A.destroy");
        return {};
    }
};

struct ManagedB
{
    static Result destroy()
    {
        events.push_back("B.destroy");
        return {};
    }
};

struct FailedDestroy
{
    static Result destroy()
    {
        events.push_back("FailedDestroy.destroy");
        return std::unexpected(
            kforge::util::Error::make<kforge::util::Error::Kind::ServiceError>("destroy boom"));
    }
};

}  // namespace

TEST_CASE("pure lvalue CTAD binding and const slot support")
{
    Db db;
    HttpServer http;
    Launcher l(db, http);
    static_assert(std::is_same_v<decltype(l), Launcher<Db, HttpServer>>);
    static_assert(std::is_lvalue_reference_v<decltype(l.get<HttpServer>())>);
    CHECK(&l.get<Db>() == &db);
    CHECK(&l.get<HttpServer>() == &http);
}

TEST_CASE("launch_all: declaration-order build with static and member dependency injection")
{
    events.clear();
    const Db db{42};
    Logger log;
    MemberSvc member{9000};
    VoidSvc v_svc;
    Launcher l(db, log, member, v_svc);

    auto r = l.launch_all();
    CHECK(r.ok());
    CHECK(member.running);
    CHECK(member.seen_conn == 42);
    CHECK(v_svc.started);
    CHECK(events == std::vector<std::string>({"MemberSvc.build", "VoidSvc.build"}));

    CHECK(l.destroy_all().ok());
    CHECK_FALSE(member.running);
    CHECK_FALSE(v_svc.started);
    CHECK(events == std::vector<std::string>({
        "MemberSvc.build", "VoidSvc.build", "VoidSvc.destroy", "MemberSvc.destroy"}));
}

TEST_CASE("non-Buildable pure-dependency slots are skipped")
{
    events.clear();
    Db db;
    Logger log;
    Launcher l(db, log);
    CHECK(l.launch_all().ok());
    CHECK(events.empty());
}

TEST_CASE("launch_all fail-fast with failing-service type tag")
{
    events.clear();
    auto l = make_launcher(own(FailsBuild{}), own(Untouched{}));
    auto r = l.launch_all();
    CHECK_FALSE(r.ok());
    CHECK(failed_by<FailsBuild>(r));
    CHECK_FALSE(failed_by<Untouched>(r));
    CHECK(r.error().kind() == kforge::util::Error::Kind::ServiceError);
    CHECK_EQ(r.error().message(), "boom");
    CHECK(events == std::vector<std::string>({"FailsBuild.build"}));
}

TEST_CASE("single launch injects deps")
{
    events.clear();
    Db db;
    HttpServer http;
    Launcher l(db, http);
    CHECK(l.launch<HttpServer>().ok());
    CHECK(HttpServer::db_seen == &db);
    CHECK(events == std::vector<std::string>({"HttpServer.build"}));
}

TEST_CASE("ServiceHost adapter adapts rvalues and non-movable types for Launcher")
{
    events.clear();
    {
        ServiceHost host;
        auto& db = host.own(Db{9});
        auto& http = host.emplace<HttpServer>();
        auto& nm = host.emplace<NonMovableSvc>(77);
        Launcher l(db, http, nm);

        CHECK(l.launch_all().ok());
        CHECK(HttpServer::db_seen == &db);
        CHECK(nm.active);
        CHECK(&l.get<NonMovableSvc>() == &nm);
    }
    CHECK(events == std::vector<std::string>({
        "HttpServer.build", "NonMovableSvc.build:77", "NonMovableSvc.destroy:77"}));
}

TEST_CASE("ManagedLauncher move semantics keep ref bindings and heap addresses stable")
{
    events.clear();
    Db db{11};
    auto a = make_launcher(
        db,
        own(Logger{}),
        own(HttpServer{}),
        emplace<NonMovableSvc>(55),
        emplace<Pipeline>());

    CHECK(a.get<Logger>().level == 2);
    Db* dbp = &a.get<Db>();
    HttpServer* hp = &a.get<HttpServer>();
    NonMovableSvc* nmp = &a.get<NonMovableSvc>();

    auto b = std::move(a);
    CHECK(&b.get<Db>() == dbp);
    CHECK(&b.get<HttpServer>() == hp);
    CHECK(&b.get<NonMovableSvc>() == nmp);
    CHECK(b.get<Logger>().level == 2);

    auto r = b.launch_all();
    CHECK(r.ok());
    CHECK(HttpServer::db_seen == &db);
    CHECK(Pipeline::http_seen == hp);
    CHECK(Pipeline::db_seen == &db);
    CHECK(b.get<NonMovableSvc>().active);
}

TEST_CASE("raw uninherited dep usable")
{
    RawDep raw;
    Launcher lr(raw);
    CHECK_EQ(lr.get<RawDep>().n, 7);
}

TEST_CASE("destroy_all reverse declaration order")
{
    events.clear();
    ManagedA a;
    ManagedB b;
    Untouched u;
    Launcher l(a, b, u);
    auto dr = l.destroy_all();
    CHECK(dr.ok());
    CHECK(events == std::vector<std::string>({"B.destroy", "A.destroy"}));
}

TEST_CASE("single destroy calls only the named service")
{
    events.clear();
    ManagedA a;
    ManagedB b;
    Launcher ls(a, b);
    CHECK(ls.destroy<ManagedA>().ok());
    CHECK(events == std::vector<std::string>({"A.destroy"}));
}

TEST_CASE("destroy_all fail-fast with failing-service type tag")
{
    events.clear();
    ManagedA a;
    FailedDestroy fd;
    Launcher lf(a, fd);
    auto rf = lf.destroy_all();
    CHECK_FALSE(rf.ok());
    CHECK(failed_by<FailedDestroy>(rf));
    CHECK_FALSE(failed_by<ManagedA>(rf));
    CHECK_EQ(rf.error().message(), "destroy boom");
    CHECK(events == std::vector<std::string>({"FailedDestroy.destroy"}));
}
