module;

#include <atomic>
#include <bit>
#include <bits/types/locale_t.h>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

export module mpmc_queue;

import backoff;
import hints;

namespace nova::mpmc {
    export enum wait_mode : std::uint8_t {
        busy_wait, // Pure spin-waiting, lowest latency but can waste CPU cycles.
        backoff_spin, // spinning with exponential backoff to reduce contention.
    };

    export template<class T, std::size_t Alignment = 0>
    class alignas(Alignment == 0 ? std::max(alignof(T), alignof(std::atomic_bool)) : Alignment) cell {
        static_assert(
            Alignment == 0 || 
            (std::has_single_bit(Alignment) && Alignment >= std::max(alignof(T), alignof(std::atomic_bool)))
        );
    public:
        using value_type = T;

        cell() noexcept =default;
        cell(const cell&) = delete;
        cell& operator=(const cell&) = delete;
        
        [[nodiscard]] bool ready(std::memory_order order) const noexcept {
            return m_ready.load(order);
        }

        void publish(bool ready) noexcept {
            m_ready.store(ready, std::memory_order_release);
        }

        template<class... Args>
        requires std::is_nothrow_constructible_v<T, Args&&...>
        void construct(Args&&... args) noexcept {
            std::construct_at(reinterpret_cast<T*>(m_storage), std::forward<Args>(args)...);
        }

        [[nodiscard]] T& value() noexcept {
            return *std::launder(reinterpret_cast<T*>(m_storage));
        }
        void destroy() noexcept { 
            std::destroy_at(std::addressof(value())); 
        }
    private:
        std::atomic_bool m_ready{false};
        alignas(T) std::byte m_storage[sizeof(T)];
    };

    inline constinit std::atomic_size_t next_token{0};
    struct thread_state {
        std::size_t token = ~std::size_t{0};
        std::size_t pop_hint = 0;
        std::size_t push_hint = 0;
    };
    
    inline constinit thread_local thread_state tls{};
    
    inline thread_state& thread_state() noexcept {
        if(tls.token == ~std::size_t{0}) [[unlikely]] {
            tls.token = next_token.fetch_add(1, std::memory_order_relaxed);
            tls.pop_hint = tls.token & 7;
            tls.push_hint = tls.token & 7;
        }
        return tls;
    }

    /**
     * This queue has been tuned and optimized for high performance task scheduling and is therefore not a strictly
     * FIFO queue.
    */
    export template<class T, wait_mode WaitMode = wait_mode::backoff_spin, class Allocator = std::allocator<cell<T>>>
    class queue final {
        using traits = std::allocator_traits<Allocator>;
        using slot_type = typename traits::value_type;
        static_assert(std::same_as<typename slot_type::value_type, T>);
        static_assert(std::same_as<typename traits::pointer, slot_type*>);
        static_assert(std::is_nothrow_default_constructible_v<slot_type>);
        static_assert(std::is_nothrow_destructible_v<T>);
        static_assert(std::atomic_size_t::is_always_lock_free);
        static_assert(std::atomic_bool::is_always_lock_free);

        struct alignas(128) side {
            std::atomic_size_t cursor{0};
        };

        struct shard { 
            side producer; 
            side consumer; 
        };

        using shard_allocator = typename traits::template rebind_alloc<shard>;
        using shard_traits = std::allocator_traits<shard_allocator>;
        static_assert(std::same_as<typename shard_traits::pointer, shard*>);
        
        static constexpr bool assignable = std::is_nothrow_move_assignable_v<T> || std::is_nothrow_copy_assignable_v<T>;
        
        static constexpr std::size_t locked = 1;
        static constexpr std::size_t unlocked_mask = ~locked;

        struct claim {
            explicit operator bool() const noexcept { 
                return slot != nullptr; 
            }
            
            void publish(bool ready) const noexcept {
                slot->publish(ready);
                owner->cursor.store(position + 2, std::memory_order_release);
            }

            slot_type* slot = nullptr;
            side* owner = nullptr;
            std::size_t position = 0;
        };
    public:
        explicit queue(std::size_t capacity, Allocator allocator = {})
            :
            m_capacity(validate_capacity(capacity)),
            m_count(m_capacity >= 256 ? 8 : m_capacity >= 64 ? 4 : m_capacity >= 16 ? 2 : 1),
            m_mask(m_count - 1),
            m_ring_capacity(m_capacity / m_count),
            m_ring_mask(m_ring_capacity - 1),
            m_shift(static_cast<uint32_t>(std::countr_zero(m_ring_capacity))),
            m_allocator(std::move(allocator))
        {
            shard_allocator alloc{m_allocator};
            m_shards = shard_traits::allocate(alloc, m_count);
            std::uninitialized_default_construct_n(m_shards, m_count);

            try {
                m_slots = traits::allocate(m_allocator, m_capacity);
            }
            catch(...) {
                std::destroy_n(m_shards, m_count);
                shard_traits::deallocate(alloc, m_shards, m_count);
                throw;
            }

            std::uninitialized_default_construct_n(m_slots, m_capacity);
        }

        queue(const queue&) = delete;
        queue& operator=(const queue&) = delete;
        queue(queue&&) = delete;
        queue& operator=(queue&&) = delete;

        ~queue() noexcept {
            if constexpr (!std::is_trivially_destructible_v<T>) {
                for(std::size_t i = 0; i != m_count; ++i) {
                    auto tail = m_shards[i].consumer.cursor.load(std::memory_order_relaxed);
                    const auto head = m_shards[i].producer.cursor.load(std::memory_order_relaxed);

                    for(; tail != head; tail += 2) {
                        slot(i, tail).destroy();
                    }
                }
            }

            std::destroy_n(m_slots, m_capacity);
            traits::deallocate(m_allocator, m_slots, m_capacity);
            shard_allocator alloc{m_allocator};
            std::destroy_n(m_shards, m_count);
            shard_traits::deallocate(alloc, m_shards, m_count);
        }

        template<class U> requires std::is_nothrow_constructible_v<T, U&&>
        void push(U&& item) noexcept { 
            emplace(std::forward<U>(item)); 
        }
        
        template<class U> requires std::is_nothrow_constructible_v<T, U&&>
        [[nodiscard]] bool try_push(U&& item) noexcept {
            return try_emplace(std::forward<U>(item));
        }

        template<class... Args> requires std::is_nothrow_constructible_v<T, Args&&...>
        void emplace(Args&&... args) noexcept {
            const auto claim = wait_claim<true>();
            claim.slot->construct(std::forward<Args>(args)...);
            claim.publish(true);
        }

        template<class... Args> requires std::is_nothrow_constructible_v<T, Args&&...>
        [[nodiscard]] bool try_emplace(Args&&... args) noexcept {
            const auto claim = try_claim_any<true>();
            if(claim) {
                claim.slot->construct(std::forward<Args>(args)...);
                claim.publish(true);
                return true;
            }
            return false;
        }

        [[nodiscard]] T pop() noexcept requires std::is_nothrow_move_constructible_v<T> {
            const auto claim = wait_claim<false>();
            T result(std::move(claim.slot->value()));
            recycle(claim);
            return result;
        }

        void pop(T& out) noexcept requires assignable {
            const auto claim = wait_claim<false>();
            assign_out(out, claim.slot->value());
            recycle(claim);
        }

        [[nodiscard]] std::optional<T> try_pop() noexcept requires std::is_nothrow_move_constructible_v<T> {
            const auto claim = try_claim_any<false>();
            if(claim) {
                std::optional<T> result(std::in_place, std::move(claim.slot->value()));
                recycle(claim);
                return result;
            }
            return std::nullopt;
        }
        [[nodiscard]] bool try_pop(T& out) noexcept requires assignable {
            const auto claim = try_claim_any<false>();
            if(claim) {
                assign_out(out, claim.slot->value());
                recycle(claim);
                return true;
            }
            return false;
        }

        [[nodiscard]] std::size_t capacity() const noexcept {
            return m_capacity; 
        }

        [[nodiscard]] std::size_t size() const noexcept {
            std::size_t total = 0;
        
            for(std::size_t i = 0; i != m_count; ++i) {
                const auto tail = m_shards[i].consumer.cursor.load(std::memory_order_relaxed) & unlocked_mask;
                const auto head = m_shards[i].producer.cursor.load(std::memory_order_relaxed) & unlocked_mask;
                const auto count = (head - tail) >> 1;
                if(count <= m_ring_capacity) {
                    total += count;
                }
            }
            return total;
        }
        
        [[nodiscard]] bool empty() const noexcept { 
            return size() == 0; 
        }
    private:
        static std::size_t validate_capacity(std::size_t capacity) {
            if(!std::has_single_bit(capacity) || capacity > (std::numeric_limits<std::size_t>::max() >> 2)) {
                throw std::invalid_argument("mpmc capacity must be a nonzero power of two");
            }
            return capacity;
        }

        [[nodiscard]] slot_type& slot(std::size_t index, std::size_t position) noexcept {
            return m_slots[(index << m_shift) + ((position >> 1) & m_ring_mask)];
        }

        static void assign_out(T& out, T& value) noexcept requires assignable {
            if constexpr(std::is_nothrow_move_assignable_v<T>) {
                out = std::move(value);
            }
            else {
                out = value;
            }
        }

        static void recycle(claim c) noexcept {
            c.slot->destroy();
            c.publish(false);
        }

        template<bool Producer>
        [[nodiscard]] claim try_claim(std::size_t index) noexcept {
            auto& shard = m_shards[index];
            auto& owner = Producer ? shard.producer : shard.consumer;
            auto pos = owner.cursor.load(std::memory_order_relaxed);

            if(pos & locked) {
                return {};
            }

            auto& item = slot(index, pos);
            if(item.ready(std::memory_order_relaxed) == Producer) {
                return {};
            }

            if(!owner.cursor.compare_exchange_strong(
                    pos,
                    pos | locked, 
                    std::memory_order_acquire, 
                    std::memory_order_relaxed)
            ) {
                return {};
            }

            if(item.ready(std::memory_order::acquire) == Producer) {
                owner.cursor.store(pos, std::memory_order_release);
                return {};
            }

            return {
                .slot = std::addressof(item),
                .owner = std::addressof(owner),
                .position = pos
            };
        }

        template<bool Producer>
        [[nodiscard]] claim try_claim_any() noexcept {
            if(m_mask == 0) {
                return try_claim<Producer>(0);
            }

            auto& state = thread_state();
            const auto first_shard = (Producer ? state.push_hint : state.pop_hint) & m_mask;
            const auto step = ((state.token >> 1) | 1) & m_mask;
            auto shard_index = first_shard;

            do {
                auto claim = try_claim<Producer>(shard_index);
                if(claim) {
                    if constexpr(Producer) {
                        const auto streak = (state.push_hint + 8) & 120;
                        state.push_hint = streak | ((shard_index + (streak == 0) * step) & m_mask);
                    }
                    else {
                        const auto streak = (state.pop_hint + 8) & 120;
                        state.pop_hint = streak | ((shard_index + (streak == 0) * step) & m_mask);
                    }
                    return claim;
                }
                shard_index = (shard_index + step) & m_mask;
            } while(shard_index != first_shard);

            if constexpr (!Producer) {
                state.pop_hint = (first_shard + step) & m_mask;
            }
            return {};
        }

        template<bool Producer>
        [[nodiscard]] claim wait_claim() noexcept {
            auto claim = try_claim_any<Producer>();
            if(claim) {
                return claim;
            }

            if constexpr (WaitMode == wait_mode::busy_wait) {
                for(;;) {
                    hint::spin_loop();
                    claim = try_claim_any<Producer>();
                    if(claim) {
                        return claim;
                    }
                }
            }
            else {
                backoff bo{};
                for(;;) {
                    bo.spin();
                    claim = try_claim_any<Producer>();
                    if(claim) {
                        return claim;
                    }
                }
            }
        }
        
        const std::size_t m_capacity;
        const std::size_t m_count; 
        const std::size_t m_mask; 
        const std::size_t m_ring_capacity;
        const std::size_t m_ring_mask;
        const uint32_t m_shift;
        [[no_unique_address]] Allocator m_allocator;
        shard* m_shards{};
        slot_type* m_slots{};
    };
}


