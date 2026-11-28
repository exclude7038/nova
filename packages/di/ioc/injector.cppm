module;

#include <concepts>
#include <cstddef>
#include <functional>
#include <type_traits>
#include <utility>

export module nova.di.injector;

export namespace nova::ioc {
    template<class... Ts> struct dependencies{};

    template<class Key> struct external {
        using key = Key;
        using deps = dependencies<>;
        static constexpr bool is_external = true;
    };

    template<class Key, class Impl = Key, class... Deps>
    struct service {
        using key = Key;
        using implementation = Impl;
        using deps = dependencies<Deps...>;
        static constexpr bool is_external = false;
        static_assert(std::convertible_to<Impl*,Key*>, "DI: invalid interface binding");
        static_assert(std::constructible_from<Impl, Deps&...>, "DI: invalid service constructor");
    };

    template<class Key, auto Factory, class... Deps>
    struct from_factory {
        using key = Key;
        using implementation = std::invoke_result_t<decltype((Factory)), Deps&...>;
        using deps = dependencies<Deps...>;
        static constexpr bool is_external = false;
        static_assert(
            std::is_object_v<implementation> && !std::is_array_v<implementation>,
            "DI: factory must return an object by value"
        );
        static_assert(std::convertible_to<implementation*, Key*>, "DI: invalid factory result");
        static_assert(std::is_nothrow_destructible_v<implementation>);
    };

    template<class Key> struct external_ref { Key& value; };

    template<class Key = void, class Impl>
    requires std::convertible_to<Impl*, std::conditional_t<std::is_void_v<Key>, Impl, Key>*>
    [[nodiscard]] constexpr auto bind_ref(Impl& value) noexcept {
        using key = std::conditional_t<std::is_void_v<Key>, Impl, Key>;
        return external_ref<key>{value};
    }
}

namespace nova::ioc {
    template<class T> struct tag {};
    template<class...> inline constexpr bool unique = true;
    template<class T, class... Rest>
    inline constexpr bool unique<T, Rest...> = (!std::same_as<T, Rest> && ...) && unique<Rest...>;

    template<class... Keys>
    struct ref_pack : external_ref<Keys>... {
        explicit constexpr ref_pack(external_ref<Keys>... refs) noexcept : external_ref<Keys>(refs)... {}

        template<class Key> static constexpr bool contains = (std::same_as<Key, Keys> || ...);

        template<class Key> constexpr Key& get() const noexcept {
            static_assert(contains<Key>, "DI: missing external reference");
            return static_cast<const external_ref<Key>&>(*this).value;
        }
    };

    template<class T, class = void> struct declared_deps { using type = dependencies<>; };
    template<class T> struct declared_deps<T, std::void_t<typename T::inject>> { using type = typename T::inject; };
    template<class T, class... Deps> struct select_deps { using type = dependencies<Deps...>; };
    template<class T> struct select_deps<T> : declared_deps<T> {};
    template<class Key, class Impl, class List> struct make_service;

    template<class Key, class Impl, class... Ds>
    struct make_service<Key, Impl, dependencies<Ds...>> { using type = service<Key, Impl, Ds...>; };

    template<class Key, class Impl, class List> struct make_isolated;
    
    template<class Key, class Impl, class... Ds>
    struct make_isolated<Key, Impl, dependencies<Ds...>> {
        static constexpr auto construct = [](Ds&... deps)
            noexcept(std::is_nothrow_constructible_v<Impl, Ds&...>) -> Impl {
            return Impl(deps...);
        };
        using type = from_factory<Key, construct, Ds...>;
    };

    struct root {
        static void lookup(...) noexcept;
        template<class Inputs> explicit constexpr root(const Inputs&) noexcept {}
    };

    template<class Graph, class Key>
    using owner_t = decltype(Graph::lookup(tag<Key>{}));

    template<class Graph, class Key>
    inline constexpr bool contains = !std::is_void_v<owner_t<Graph, Key>>;

    template<class Key, class Graph>
    [[nodiscard]] constexpr decltype(auto) resolve(Graph& graph) noexcept {
        using owner = owner_t<std::remove_const_t<Graph>, Key>;
        static_assert(!std::is_void_v<owner>, "DI: service not registered");

        if constexpr (!std::is_void_v<owner>) {
            using qualified_owner = std::conditional_t<std::is_const_v<Graph>, const owner, owner>;
            return static_cast<qualified_owner&>(graph).value();
        }
    }

    template<class Base, class Spec> class layer;

    template<class Base, class Key>
    class layer<Base, external<Key>> : public Base {
        static_assert(!contains<Base, Key>, "DI: duplicate service key");
    public:
        using Base::lookup;
        static layer lookup(tag<Key>) noexcept;

        template<class Inputs>
        explicit constexpr layer(const Inputs& inputs) noexcept(noexcept(Base(inputs)))
            :
            Base(inputs), 
            m_value(inputs.template get<Key>()) 
        {}

        [[nodiscard]] constexpr Key& value() noexcept { 
            return m_value; 
        }

        [[nodiscard]] constexpr const Key& value() const noexcept { 
            return m_value; 
        }
    private:
        Key& m_value;
    };

    template<class Base, class Key, class Impl, class... Deps>
    class layer<Base, service<Key, Impl, Deps...>> : public Base {
        static_assert(!contains<Base, Key>, "DI: duplicate service key");
        static_assert((contains<Base, Deps> && ...), "DI: missing dependency, invalid order or cycle");
    public:
        using Base::lookup;
        static layer lookup(tag<Key>) noexcept;
        
        template<class Inputs>
        explicit constexpr layer(const Inputs& inputs) 
            noexcept(noexcept(Base(inputs)) && std::is_nothrow_constructible_v<Impl, Deps&...>)
            :
            Base(inputs), 
            m_value(resolve<Deps>(static_cast<Base&>(*this))...) 
        {}

        [[nodiscard]] constexpr Key& value() noexcept { 
            return m_value; 
        }
        
        [[nodiscard]] constexpr const Key& value() const noexcept { 
            return m_value; 
        }
    private:
        [[no_unique_address]] Impl m_value;
    };

    template<class Base, class Key, auto Factory, class... Deps>
    class layer<Base, from_factory<Key, Factory, Deps...>> : public Base {
        using Impl = typename from_factory<Key, Factory, Deps...>::implementation;
        static_assert(!contains<Base, Key>, "DI: duplicate service key");
        static_assert((contains<Base, Deps> && ...), "DI: missing dependency, invalid order or cycle");
    public:
        using Base::lookup;
        static layer lookup(tag<Key>) noexcept;
        
        template<class Inputs>
        explicit constexpr layer(const Inputs& inputs)
            noexcept(noexcept(Base(inputs)) && std::is_nothrow_invocable_v<decltype((Factory)), Deps&...>)
            :
            Base(inputs), 
            m_value(std::invoke(Factory, resolve<Deps>(static_cast<Base&>(*this))...)) 
        {}

        [[nodiscard]] constexpr Key& value() noexcept { 
            return m_value;
        }
        
        [[nodiscard]] constexpr const Key& value() const noexcept { 
            return m_value; 
        }
    private:
        Impl m_value;
    };

    template<class Base, class... Specs> struct graph { using type = Base; };
    template<class Base, class First, class... Rest>
    struct graph<Base, First, Rest...> : graph<layer<Base, First>, Rest...> {};

    template<class... Ts> struct list {};
    template<class List, class... Specs> struct external_keys { using type = List; };
    template<class... Keys, class First, class... Rest>
    struct external_keys<list<Keys...>, First, Rest...> : external_keys<
        std::conditional_t<First::is_external, list<Keys..., typename First::key>, list<Keys...>>, Rest...
    > {};

    template<class Key, class Parent, class Inputs>
    constexpr auto scope_ref(Parent& parent, const Inputs& inputs) noexcept {
        if constexpr (Inputs::template contains<Key>) {
            return bind_ref<Key>(inputs.template get<Key>());
        }
        else { 
            return bind_ref<Key>(parent.template resolve<Key>());
        }
    }
}

export namespace nova::ioc {
    template<class T> using borrow = external<T>;
    template<class T, class... Deps>
    using use = typename make_service<T, T, typename select_deps<T, Deps...>::type>::type;

    template<class Key, class Impl, class... Deps>
    using bind = typename make_service<Key, Impl, typename select_deps<Impl, Deps...>::type>::type;

    template<class T, class... Deps>
    using isolated = typename make_isolated<T, T, typename select_deps<T, Deps...>::type>::type;

    template<class Key, class Impl, class... Deps>
    using bind_isolated = typename make_isolated<Key, Impl, typename select_deps<Impl, Deps...>::type>::type;

    template<class... Specs>
    class injector final : private graph<root, Specs...>::type {
        using base = typename graph<root, Specs...>::type;

        template<class Key>
        static constexpr bool is_external_key = ((Specs::is_external && std::same_as<Key, typename Specs::key>) || ...);
    public:
        template<class T> static constexpr bool contains = nova::ioc::contains<base, T>;

        template<class... Keys>
        requires (
            unique<Keys...> && 
            (is_external_key<Keys> && ...) &&
            sizeof...(Keys) == (std::size_t{0} + ... + std::size_t(Specs::is_external))
        )
        explicit constexpr injector(external_ref<Keys>... refs) noexcept(noexcept(base(ref_pack<Keys...>{refs...})))
            : 
            base(ref_pack<Keys...>{refs...}) 
        {}

        injector(const injector&) = delete;
        injector(injector&&) = delete;
        injector& operator=(const injector&) = delete;
        injector& operator=(injector&&) = delete;

        template<class T> [[nodiscard]] constexpr T& resolve() & noexcept {
            return nova::ioc::resolve<T>(static_cast<base&>(*this));
        }
        template<class T> [[nodiscard]] constexpr const T& resolve() const & noexcept {
            return nova::ioc::resolve<T>(static_cast<const base&>(*this));
        }

        template<class T> const T& resolve() const && = delete;

        template<class T> [[nodiscard]] constexpr T& get() & noexcept { 
            return resolve<T>(); 
        }
        
        template<class T> [[nodiscard]] constexpr const T& get() const & noexcept { 
            return resolve<T>(); 
        }
        
        template<class T> const T& get() const && = delete;

        template<class T, class... Deps, class... Args>
        requires std::constructible_from<T, Deps&..., Args&&...>
        [[nodiscard]] constexpr T make(Args&&... args) &
            noexcept(std::is_nothrow_constructible_v<T, Deps&..., Args&&...>) {
            return T(resolve<Deps>()..., std::forward<Args>(args)...);
        }

        template<class T, class... Args>
        [[nodiscard]] constexpr T create(Args&&... args) &
            noexcept(noexcept(create_impl<T>(typename declared_deps<T>::type{}, std::forward<Args>(args)...))) {
            return create_impl<T>(typename declared_deps<T>::type{}, std::forward<Args>(args)...);
        }

        template<class... Deps, class F, class... Args>
        requires std::invocable<F&&, Deps&..., Args&&...>
        constexpr decltype(auto) invoke(F&& factory, Args&&... args) &
            noexcept(std::is_nothrow_invocable_v<F&&, Deps&..., Args&&...>) {
            return std::invoke(std::forward<F>(factory), resolve<Deps>()..., std::forward<Args>(args)...);
        }

        template<class... ChildSpecs, class... Keys>
        requires (unique<Keys...> && ((injector<ChildSpecs...>::template is_external_key<Keys>) && ...))
        [[nodiscard]] constexpr auto scope(external_ref<Keys>... refs) & {
            using child = injector<ChildSpecs...>;
            using keys = typename external_keys<list<>, ChildSpecs...>::type;
            return make_scope<child>(*this, keys{}, ref_pack<Keys...>{refs...});
        }
    private:
        template<class T, class... Deps, class... Args>
        [[nodiscard]] constexpr T create_impl(dependencies<Deps...>, Args&&... args) &
            noexcept(std::is_nothrow_constructible_v<T, Deps&..., Args&&...>) {
            return make<T, Deps...>(std::forward<Args>(args)...);
        }

        template<class Child, class... Keys, class Inputs>
        static constexpr Child make_scope(injector& parent, list<Keys...>, const Inputs& inputs) {
            return Child{ scope_ref<Keys>(parent, inputs)...};
        }

        template<class...> friend class injector;
    };
}

