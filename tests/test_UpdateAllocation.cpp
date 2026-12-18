#include <catch2/catch_all.hpp>
#include <libecs-cpp/ecs.hpp>
#include <atomic>
#include <cstdlib>
#include <chrono>
#include <cstddef>
#include <memory>
#include <new>
#include <string>
#include <vector>

// Counting allocator: every replaceable form of global operator new counts
// only while the measuring flag is set. The flag is cleared before any
// REQUIRE so the test framework's own allocations are never counted.
namespace
{
    std::atomic<bool> measuring{false};
    std::atomic<std::size_t> allocationCount{0};

    inline void count() noexcept
    {
        if (measuring.load(std::memory_order_relaxed))
            allocationCount.fetch_add(1, std::memory_order_relaxed);
    }

    inline void *plainAlloc(std::size_t size)
    {
        void *p = std::malloc(size == 0 ? 1 : size);
        return p;
    }

    inline void *alignedAlloc(std::size_t size, std::size_t alignment)
    {
        if (size == 0)
            size = 1;
#ifdef _WIN32
        return _aligned_malloc(size, alignment);
#else
        std::size_t rounded = (size + alignment - 1) / alignment * alignment;
        return std::aligned_alloc(alignment, rounded);
#endif
    }

    inline void alignedFree(void *p) noexcept
    {
#ifdef _WIN32
        _aligned_free(p);
#else
        std::free(p);
#endif
    }
}

void *operator new(std::size_t size)
{
    count();
    if (void *p = plainAlloc(size))
        return p;
    throw std::bad_alloc();
}
void *operator new[](std::size_t size)
{
    count();
    if (void *p = plainAlloc(size))
        return p;
    throw std::bad_alloc();
}
void *operator new(std::size_t size, const std::nothrow_t &) noexcept
{
    count();
    return plainAlloc(size);
}
void *operator new[](std::size_t size, const std::nothrow_t &) noexcept
{
    count();
    return plainAlloc(size);
}
void *operator new(std::size_t size, std::align_val_t al)
{
    count();
    if (void *p = alignedAlloc(size, static_cast<std::size_t>(al)))
        return p;
    throw std::bad_alloc();
}
void *operator new[](std::size_t size, std::align_val_t al)
{
    count();
    if (void *p = alignedAlloc(size, static_cast<std::size_t>(al)))
        return p;
    throw std::bad_alloc();
}
void *operator new(std::size_t size, std::align_val_t al, const std::nothrow_t &) noexcept
{
    count();
    return alignedAlloc(size, static_cast<std::size_t>(al));
}
void *operator new[](std::size_t size, std::align_val_t al, const std::nothrow_t &) noexcept
{
    count();
    return alignedAlloc(size, static_cast<std::size_t>(al));
}

// The replacement delete functions release memory that the replacement new functions above allocate with
// malloc; GCC cannot see that pairing and reports a mismatch once it inlines them.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif
void operator delete(void *p) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }
void operator delete[](void *p, std::size_t) noexcept { std::free(p); }
void operator delete(void *p, const std::nothrow_t &) noexcept { std::free(p); }
void operator delete[](void *p, const std::nothrow_t &) noexcept { std::free(p); }
void operator delete(void *p, std::align_val_t) noexcept { alignedFree(p); }
void operator delete[](void *p, std::align_val_t) noexcept { alignedFree(p); }
void operator delete(void *p, std::size_t, std::align_val_t) noexcept { alignedFree(p); }
void operator delete[](void *p, std::size_t, std::align_val_t) noexcept { alignedFree(p); }
void operator delete(void *p, std::align_val_t, const std::nothrow_t &) noexcept { alignedFree(p); }
void operator delete[](void *p, std::align_val_t, const std::nothrow_t &) noexcept { alignedFree(p); }
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

namespace
{
    class CountingSystem : public ecs::System
    {
      public:
        explicit CountingSystem(const std::string &handle) : ecs::System(handle)
        {
            this->Timing = ecs::Timing(std::chrono::microseconds(0));
        }
        nlohmann::json Export() const override { return nlohmann::json::object(); }
        void Update() override { this->updates++; }
        int updates = 0;
        int timerFires = 0;
        void AddTimer()
        {
            int *fires = &this->timerFires;
            this->TimerAdd(ecs::Timer("tick", [fires]() { (*fires)++; }, std::chrono::microseconds(0), true));
        }
    };

    class RemovingSystem : public ecs::System
    {
      public:
        RemovingSystem(const std::string &handle, std::string victim)
          : ecs::System(handle), victim(std::move(victim))
        {
            this->Timing = ecs::Timing(std::chrono::microseconds(0));
        }
        nlohmann::json Export() const override { return nlohmann::json::object(); }
        void Update() override
        {
            if (this->armed)
            {
                this->armed = false;
                this->Container->SystemDestroy(this->victim);
            }
        }
        bool armed = false;
        std::string victim;
    };

    std::string longHandle(int i)
    {
        return "update-allocation-system-handle-number-" + std::to_string(i);
    }

    // Builds a world of `count` systems whose first system removes the last
    // one when armed, runs a warm-up pass, then returns the allocation count
    // of one measured pass that performs the removal.
    std::size_t removalPassAllocations(int count)
    {
        ecs::Manager manager;
        auto container = manager.Container("allocation-removal");
        auto *first = static_cast<RemovingSystem *>(container->System(
          std::make_unique<RemovingSystem>(longHandle(0), longHandle(count - 1))));
        for (int i = 1; i < count; i++)
            container->System(std::make_unique<CountingSystem>(longHandle(i)));

        container->Update();

        first->armed = true;
        allocationCount = 0;
        measuring = true;
        container->Update();
        measuring = false;
        std::size_t result = allocationCount.load();

        REQUIRE_FALSE(container->Systems.contains(longHandle(count - 1)));
        return result;
    }
}

TEST_CASE("An update pass with no changes does not allocate", "[UpdateAllocation]")
{
    ecs::Manager manager;
    auto container = manager.Container("allocation-steady");
    std::vector<CountingSystem *> systems;
    for (int i = 0; i < 50; i++)
    {
        auto *s = static_cast<CountingSystem *>(
          container->System(std::make_unique<CountingSystem>(longHandle(i))));
        s->AddTimer();
        systems.push_back(s);
    }

    container->Update(); // warm-up

    allocationCount = 0;
    measuring = true;
    for (int i = 0; i < 100; i++)
        container->Update();
    measuring = false;
    std::size_t allocations = allocationCount.load();

    REQUIRE(allocations == 0);
    for (auto *s : systems)
    {
        REQUIRE(s->updates == 101);
        REQUIRE(s->timerFires == 101);
    }
}

TEST_CASE("An update pass with one removal allocates independently of system count", "[UpdateAllocation]")
{
    std::size_t small = removalPassAllocations(10);
    std::size_t large = removalPassAllocations(200);

    REQUIRE(small == large);
    REQUIRE(small <= 4);
}

namespace
{
    class LookupComponent : public ecs::Component
    {
      public:
        explicit LookupComponent(const std::string &type)
        {
            this->Type = type;
        }
        nlohmann::json Export() const override { return nlohmann::json::object(); }
    };

    class OtherLookupComponent : public ecs::Component
    {
      public:
        OtherLookupComponent()
        {
            this->Type = "LookupKind";
        }
        nlohmann::json Export() const override { return nlohmann::json::object(); }
    };

    /*! A world with a present component, an entity without one, and a stored component of another kind. */
    struct LookupWorld
    {
        LookupWorld()
        {
            this->container = this->manager.Container("allocation-lookup");
            this->container->Entity("present")->Component(std::make_unique<LookupComponent>("LookupKind"));
            this->container->Entity("bare");
            this->container->Entity("other")->Component(std::make_unique<OtherLookupComponent>());
            this->container->Entity("long")->Component(std::make_unique<LookupComponent>("VelocityComponent"));
        }

        ecs::Manager manager;
        ecs::Container *container = nullptr;
        const std::string present = "present";
        const std::string bare = "bare";
        const std::string other = "other";
        const std::string unknown = "nobody";
        const std::string kind = "LookupKind";
        const std::string unusedKind = "NeverUsedKind";
    };

    template<class Body>
    std::size_t allocationsOf(int calls, Body body)
    {
        body(); // warm-up
        allocationCount = 0;
        measuring = true;
        for(int i = 0; i < calls; i++)
            body();
        measuring = false;
        return allocationCount.load();
    }
}

// This case must stay ahead of every other case that calls ComponentsGet(): it measures the first request
// for a missing type name in the program, which a warm-up call would hide.
TEST_CASE("The first request for an unused type name does not allocate", "[UpdateAllocation]")
{
    LookupWorld w;

    allocationCount = 0;
    measuring = true;
    const auto &found = w.container->ComponentsGet(w.unusedKind);
    measuring = false;
    const std::size_t allocations = allocationCount.load();

    REQUIRE(allocations == 0);
    REQUIRE(found.empty());
}

TEST_CASE("Visiting a type name does not allocate", "[UpdateAllocation]")
{
    LookupWorld w;
    constexpr int calls = 100000;
    const std::string emptyKind;
    std::size_t visited = 0;

    auto visit = [&](const std::string &kind) {
        for(const auto &[entity, component] : w.container->ComponentsGet(kind))
            visited += component ? 1 : 0;
    };

    SECTION("used")
    {
        REQUIRE(allocationsOf(calls, [&]() { visit(w.kind); }) == 0);
        REQUIRE(visited == 2 * (static_cast<std::size_t>(calls) + 1));
    }
    SECTION("unused")
    {
        REQUIRE(allocationsOf(calls, [&]() { visit(w.unusedKind); }) == 0);
        REQUIRE(visited == 0);
    }
    SECTION("empty name")
    {
        REQUIRE(allocationsOf(calls, [&]() { visit(emptyKind); }) == 0);
        REQUIRE(visited == 0);
    }
}

TEST_CASE("Component lookup does not allocate", "[UpdateAllocation]")
{
    LookupWorld w;
    constexpr int calls = 100000;
    int found = 0;

    SECTION("present")
    {
        REQUIRE(allocationsOf(calls, [&]() { found += w.container->ComponentGet<LookupComponent>(w.present, w.kind) ? 1 : 0; }) == 0);
    }
    SECTION("absent component")
    {
        REQUIRE(allocationsOf(calls, [&]() { found += w.container->ComponentGet<LookupComponent>(w.bare, w.kind) ? 1 : 0; }) == 0);
    }
    SECTION("unused type")
    {
        REQUIRE(allocationsOf(calls, [&]() { found += w.container->ComponentGet<LookupComponent>(w.present, w.unusedKind) ? 1 : 0; }) == 0);
    }
    SECTION("unknown entity")
    {
        REQUIRE(allocationsOf(calls, [&]() { found += w.container->ComponentGet<LookupComponent>(w.unknown, w.kind) ? 1 : 0; }) == 0);
    }
    SECTION("mismatched kind")
    {
        REQUIRE(allocationsOf(calls, [&]() { found += w.container->ComponentGet<LookupComponent>(w.other, w.kind) ? 1 : 0; }) == 0);
    }
    SECTION("through the entity")
    {
        auto *entity = w.container->Entity(w.present);
        REQUIRE(allocationsOf(calls, [&]() { found += entity->ComponentGet<LookupComponent>(w.kind) ? 1 : 0; }) == 0);
    }
    REQUIRE(found >= 0);
}

TEST_CASE("Component question does not allocate", "[UpdateAllocation]")
{
    LookupWorld w;
    constexpr int calls = 100000;
    int found = 0;

    SECTION("present")
    {
        REQUIRE(allocationsOf(calls, [&]() { found += w.container->ComponentHas(w.present, w.kind) ? 1 : 0; }) == 0);
    }
    SECTION("absent component")
    {
        REQUIRE(allocationsOf(calls, [&]() { found += w.container->ComponentHas(w.bare, w.kind) ? 1 : 0; }) == 0);
    }
    SECTION("unused type")
    {
        REQUIRE(allocationsOf(calls, [&]() { found += w.container->ComponentHas(w.present, w.unusedKind) ? 1 : 0; }) == 0);
    }
    SECTION("unknown entity")
    {
        REQUIRE(allocationsOf(calls, [&]() { found += w.container->ComponentHas(w.unknown, w.kind) ? 1 : 0; }) == 0);
    }
    SECTION("mismatched kind")
    {
        REQUIRE(allocationsOf(calls, [&]() { found += w.container->ComponentHas(w.other, w.kind) ? 1 : 0; }) == 0);
    }
    SECTION("through the entity")
    {
        auto *entity = w.container->Entity(w.present);
        REQUIRE(allocationsOf(calls, [&]() { found += entity->ComponentHas(w.kind) ? 1 : 0; }) == 0);
    }
    REQUIRE(found >= 0);
}

TEST_CASE("A short string literal does not allocate and a long one allocates at most once per call", "[UpdateAllocation]")
{
    LookupWorld w;
    constexpr int calls = 10000;
    int found = 0;

    // The standard string keeps up to 15 characters inside the object; a longer literal needs a buffer
    // when it is turned into a string for the call.
    REQUIRE(allocationsOf(calls, [&]() { found += w.container->ComponentHas("present", "Position") ? 1 : 0; }) == 0);
    REQUIRE(allocationsOf(calls, [&]() { found += w.container->ComponentGet<LookupComponent>("present", "Position") ? 1 : 0; }) == 0);

    REQUIRE(allocationsOf(calls, [&]() { found += w.container->ComponentHas("long", "VelocityComponent") ? 1 : 0; }) <= static_cast<std::size_t>(calls));
    REQUIRE(allocationsOf(calls, [&]() { found += w.container->ComponentGet<LookupComponent>("long", "VelocityComponent") ? 1 : 0; }) <= static_cast<std::size_t>(calls));
    REQUIRE(found == 2 * (calls + 1));
}

TEST_CASE("Resource retrieval does not allocate", "[UpdateAllocation]")
{
    ecs::Manager manager;
    auto *container = manager.Container("allocation-resource");
    container->ResourceAdd("present-resource", ecs::Resource{std::vector<uint8_t>(1024, 1)});
    const std::string existing = "present-resource";
    const std::string unknown = "missing-resource";
    int found = 0;

    SECTION("existing name")
    {
        REQUIRE(allocationsOf(100000, [&]() { found += container->ResourceGet(existing) ? 1 : 0; }) == 0);
    }
    SECTION("unknown name")
    {
        REQUIRE(allocationsOf(100000, [&]() { found += container->ResourceGet(unknown) ? 1 : 0; }) == 0);
    }
    REQUIRE(found >= 0);
}
