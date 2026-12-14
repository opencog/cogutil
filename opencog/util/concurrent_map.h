/*
 * opencog/util/concurrent_map.h
 *
 * A thread-safe keyed container (key -> mapped value), modeled on the
 * concurrent_set / concurrent_queue / concurrent_stack containers in this
 * directory: the same producer/consumer blocking semantics, watermark
 * backpressure, and cancel/close lifecycle.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License v3 as
 * published by the Free Software Foundation and including the exceptions
 * at http://opencog.org/wiki/Licenses
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program; if not, write to:
 * Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

#ifndef _OC_CONCURRENT_MAP_H
#define _OC_CONCURRENT_MAP_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

/** \addtogroup grp_cogutil
 *  @{
 */

//! Represents a thread-safe std::unordered_map. Because the map can only
/// ever hold a single copy of a key, it provides a basic de-duplication
/// service for keyed values: key -> one mapped value.
///
/// This implements a thread-safe map: any thread can insert stuff keyed
/// by a Key, and any other thread can remove stuff from it.  If the map
/// is empty, the thread attempting to remove stuff will block.  If the
/// map is empty, and something is added to the map, and there is some
/// thread blocked on the map, then that thread will be woken up.
///
/// The function provided here is almost identical to that provided by
/// the concurrent_set/concurrent_queue/concurrent_stack classes (in this
/// directory), except that this is a keyed container: entries are stored
/// as (key, mapped-value) pairs, and the blocking take can return either
/// the mapped value alone or the (key, value) pair.  When an entry is
/// gotten, it is erased from the map.  It employs the same cancellation
/// and condition-wait mechanisms as those classes.
///
/// Since the map is unordered (std::unordered_map), there is no
/// meaningful iteration order: gets return arbitrary entries, and are
/// guaranteed NOT to be fair (same caveat as concurrent_set).  The
/// reverse flag on try_get() is kept for API symmetry with
/// concurrent_set::try_get, but has no meaning here: both settings
/// return arbitrary entries.
///
/// The Key and Mapped types are arbitrary C++ types.  Hashing and
/// equality are supplied by the caller: std::hash<Key> / std::equal_to<Key>
/// by default, or any custom functor.

template<typename Key, typename Mapped,
         typename Hash  = std::hash<Key>,
         typename Equal = std::equal_to<Key>>
class concurrent_map
{
private:
    std::unordered_map<Key, Mapped, Hash, Equal> the_map;
    mutable std::mutex the_mutex;
    std::condition_variable the_cond;
    std::condition_variable _watermark_cond;
    bool is_canceled;
    size_t _high_watermark;
    size_t _low_watermark;
    std::atomic<size_t> _blocked_inserters;

    concurrent_map(const concurrent_map&) = delete;  // disable copying
    concurrent_map& operator=(const concurrent_map&) = delete; // no assign

public:
    concurrent_map(void)
        : the_map(), the_mutex(), the_cond(), _watermark_cond(),
          is_canceled(false),
          _high_watermark(DEFAULT_HIGH_WATER_MARK),
          _low_watermark(DEFAULT_LOW_WATER_MARK),
          _blocked_inserters(0)
    {}
    ~concurrent_map()
    { if (not is_canceled) cancel(); }

    struct Canceled : public std::exception
    {
        const char * what() { return "Cancellation of wait on concurrent_map"; }
    };

    // These limits seem ... reasonable ... (same as the sibling containers)
    static constexpr size_t DEFAULT_HIGH_WATER_MARK = INT32_MAX;
    static constexpr size_t DEFAULT_LOW_WATER_MARK = INT32_MAX - 65536;

private:
    /// Insert the (key, value) pair into the map, following the same
    /// conventions as the sibling containers' insert/push: throw
    /// Canceled if canceled, block at the high watermark (with
    /// hysteresis), notify a waiting taker, cascade to blocked inserters.
    /// Return true if the key was not already in the map.
    template<typename InsertFunc>
    bool insert_impl(InsertFunc&& do_insert)
    {
        std::unique_lock<std::mutex> lock(the_mutex);
        if (is_canceled) throw Canceled();

        // Block if map is at or above high watermark
        bool was_blocked = false;
        if (the_map.size() >= _high_watermark)
        {
            was_blocked = true;
            _blocked_inserters++;
            while (the_map.size() >= _high_watermark and not is_canceled)
            {
                _watermark_cond.wait(lock);
            }
            _blocked_inserters--;
            if (is_canceled) throw Canceled();
        }

        size_t before = the_map.size();
        do_insert();
        size_t after = the_map.size();

        // If this inserter was blocked and there are still blocked
        // inserters waiting, notify them all so they can check if
        // there's room.
        bool should_cascade = (was_blocked and _blocked_inserters > 0);

        lock.unlock();
        the_cond.notify_one();

        if (should_cascade)
            _watermark_cond.notify_all();

        return before < after;
    }

public:
    /// Insert the (key, value) pair into the map. Return true if the
    /// key was not already in the map, else return false (the existing
    /// value is kept; keys are unique).
    bool insert(const Key& key, const Mapped& value)
    {
        return insert_impl([&]() { the_map.emplace(key, value); });
    }
    bool insert(Key&& key, Mapped&& value)
    {
        return insert_impl([&]() { the_map.emplace(std::move(key), std::move(value)); });
    }

    /// Atomic find-or-create: "try" the insert of (key, factory()); if
    /// the key is already present, the insert fails and the existing
    /// mapped value is returned instead; otherwise the factory is invoked
    /// and the new entry inserted.  Two threads racing on the same new
    /// key cannot create two entries.
    ///
    /// Follows the insert-side conventions: throws Canceled if canceled,
    /// and blocks at the high watermark while waiting to create.  An
    /// existing key is returned at once (fast path), without watermark
    /// blocking and without invoking the factory.
    ///
    /// The factory runs OUTSIDE the mutex (protected sections are
    /// minimized); it must be thread-safe: it may be invoked concurrently
    /// from multiple threads, and it may be invoked even when its result
    /// is subsequently discarded on a key collision.
    Mapped try_insert(const Key& key, std::function<Mapped()> factory)
    {
        bool was_blocked = false;
        {
            std::unique_lock<std::mutex> lock(the_mutex);
            if (is_canceled) throw Canceled();

            auto it = the_map.find(key);
            if (it != the_map.end()) return it->second;

            // Block if map is at or above high watermark
            if (the_map.size() >= _high_watermark)
            {
                was_blocked = true;
                _blocked_inserters++;
                while (the_map.size() >= _high_watermark and not is_canceled)
                {
                    _watermark_cond.wait(lock);
                }
                _blocked_inserters--;
                if (is_canceled) throw Canceled();
            }
        }

        // Construct outside the mutex.
        Mapped value = factory();

        {
            std::unique_lock<std::mutex> lock(the_mutex);
            if (is_canceled) throw Canceled();

            auto it = the_map.find(key);
            if (it != the_map.end()) return it->second;  // discard value

            auto res = the_map.emplace(key, std::move(value));
            Mapped result = res.first->second;  // copy while locked

            lock.unlock();
            the_cond.notify_one();

            if (was_blocked and _blocked_inserters > 0)
                _watermark_cond.notify_all();

            return result;
        }
    }

    /// Return the mapped value for the key, or std::nullopt if absent.
    std::optional<Mapped> lookup(const Key& key) const
    {
        std::lock_guard<std::mutex> lock(the_mutex);
        auto it = the_map.find(key);
        if (it == the_map.end()) return std::nullopt;
        return it->second;
    }

    /// Remove the entry for the key. Return the number of entries
    /// removed, i.e. 1 or 0, depending on whether the key was found
    /// (or not) in the map.
    size_t erase(const Key& key)
    {
        std::lock_guard<std::mutex> lock(the_mutex);
        return the_map.erase(key);
    }

    /// Return true if the map is empty at this instant in time.
    /// Since other threads may have inserted or removed immediately
    /// after this call, the emptiness of the map may have
    /// changed by the time the caller looks at it.
    /// (Same quirk as the sibling containers: throws Canceled when
    /// the map is canceled.)
    bool is_empty() const
    {
        std::lock_guard<std::mutex> lock(the_mutex);
        if (is_canceled) throw Canceled();
        return the_map.empty();
    }

    /// Return true if the map is at/above high watermark or has
    /// blocked inserters.
    bool is_full() const
    {
        std::lock_guard<std::mutex> lock(the_mutex);
        return the_map.size() >= _high_watermark or _blocked_inserters > 0;
    }

    /// Return the size of the map at this instant in time.
    /// Since other threads may have inserted or removed immediately
    /// after this call, the size may have become incorrect by
    /// the time the caller looks at it.
    size_t size() const
    {
        std::lock_guard<std::mutex> lock(the_mutex);
        return the_map.size();
    }

    /// Return a copy of the entire map, as it is at this particular
    /// moment in time.
    std::unordered_map<Key, Mapped, Hash, Equal> snapshot() const
    {
        std::lock_guard<std::mutex> lock(the_mutex);
        std::unordered_map<Key, Mapped, Hash, Equal> copy(the_map);
        return copy;
    }

    /// Return one mapped value, any mapped value, from the map, as it
    /// is right now.  Since the map is unordered, which entry is chosen
    /// is arbitrary.
    std::optional<Mapped> peek() const
    {
        std::lock_guard<std::mutex> lock(the_mutex);
        if (the_map.empty()) return std::nullopt;
        return the_map.begin()->second;
    }

    /// Erase all entries from the map.
    void clear()
    {
        std::lock_guard<std::mutex> lock(the_mutex);
        the_map.clear();
    }

#define COMMON_WATERMARK_NOTIFY {                         \
        /* Wake up waiting pushers when dropping below */ \
        /* low watermark. (hysteresis)                 */ \
        bool should_notify = (_blocked_inserters > 0) and \
                             (the_map.size() < _low_watermark); \
        lock.unlock();                                    \
        if (should_notify)                                \
            _watermark_cond.notify_all(); }

    /// Try to get an entry from the map. Return true if success,
    /// else return false. The entry is erased from the map.
    /// Since the map is unordered, the entry chosen is arbitrary; the
    /// reverse flag is kept for API symmetry with concurrent_set, but
    /// has no meaning here.
    ///
    /// This works even if the map is closed, and can therefore be
    /// used to drain a closed map.
    bool try_get(Mapped& value, bool reverse = false)
    {
        std::unique_lock<std::mutex> lock(the_mutex);
        if (the_map.empty())
            return false;

        auto it = the_map.begin();
        value = it->second;
        the_map.erase(it);

        COMMON_WATERMARK_NOTIFY
        return true;
    }

    /// Same as above, but tries to get at most `nelt` of them. If there
    /// are fewer, then fewer are returned. The goal here is to reduce the
    /// number of locks taken.
    std::vector<Mapped> try_get(size_t nelt, bool reverse = false)
    {
        std::vector<Mapped> elvec;

        std::unique_lock<std::mutex> lock(the_mutex);
        if (the_map.empty())
            return elvec;

        if (the_map.size() < nelt) nelt = the_map.size();

        for (size_t j = 0; j < nelt; j++)
        {
            auto it = the_map.begin();
            elvec.emplace_back(it->second);
            the_map.erase(it);
        }

        COMMON_WATERMARK_NOTIFY
        return elvec;
    }

    /// Same as try_get(Mapped&), but the key is handed back together
    /// with the value. Needed because a take erases the entry, so the
    /// key of a taken entry is otherwise unrecoverable.
    bool try_get(std::pair<Key, Mapped>& entry, bool reverse = false)
    {
        std::unique_lock<std::mutex> lock(the_mutex);
        if (the_map.empty())
            return false;

        auto it = the_map.begin();
        entry = *it;
        the_map.erase(it);

        COMMON_WATERMARK_NOTIFY
        return true;
    }

#define COMMON_COND_WAIT(DO_THING)                           \
        std::unique_lock<std::mutex> lock(the_mutex);        \
        /* Use two nested loops here.  It can happen that */ \
        /* the cond wakes up, and yet the map is empty. */ \
        do {                                                 \
            while (the_map.empty() and not is_canceled)      \
                the_cond.wait(lock);                         \
            if (is_canceled) DO_THING;                       \
        } while (the_map.empty());

    /// Get an entry from the map. Block if the map is empty.
    /// The entry is erased from the map, before this returns.
    /// If the map is canceled, this throws Canceled immediately --
    /// even if entries remain (same contract as the sibling
    /// containers).  Drain a closed map via try_get() or
    /// wait_and_take_all().
    void get(Mapped& value)
    {
        COMMON_COND_WAIT({ throw Canceled(); })

        auto it = the_map.begin();
        value = it->second;
        the_map.erase(it);

        COMMON_WATERMARK_NOTIFY
    }
    void wait_get(Mapped& value) { get(value); }

    /// Same as get(Mapped&), but the key is handed back together
    /// with the value.
    void get(std::pair<Key, Mapped>& entry)
    {
        COMMON_COND_WAIT({ throw Canceled(); })

        auto it = the_map.begin();
        entry = *it;
        the_map.erase(it);

        COMMON_WATERMARK_NOTIFY
    }
    void wait_get(std::pair<Key, Mapped>& entry) { get(entry); }

#undef COMMON_WATERMARK_NOTIFY

    Mapped value_get()
    {
        Mapped value;
        get(value);
        return value;
    }

    std::unordered_map<Key, Mapped, Hash, Equal> wait_and_take_all()
    {
        COMMON_COND_WAIT({ break; })

        std::unordered_map<Key, Mapped, Hash, Equal> retval;
        std::swap(retval, the_map);
        return retval;
    }
#undef COMMON_COND_WAIT

    /// A weak barrier.  This will block as long as the map is empty,
    /// returning only when the map isn't. It's "weak", because while
    /// it waits, other threads may insert and then remove something from
    /// the map, while this thread slept the entire time. However,
    /// if this call does return, then the map is almost surely not
    /// empty.  "Almost surely" means that none of the other threads
    /// that are currently waiting to get from the map will be woken.
    void barrier()
    {
        std::unique_lock<std::mutex> lock(the_mutex);

        while (the_map.empty() and not is_canceled)
        {
            the_cond.wait(lock);
        }
        if (is_canceled) throw Canceled();
    }

    /// Set the high and low watermarks for the map.
    /// When the map size reaches or exceeds the high watermark,
    /// insert() operations will block until the size drops below
    /// the low watermark.
    void set_watermarks(size_t high, size_t low)
    {
        std::lock_guard<std::mutex> lock(the_mutex);
        _high_watermark = high;
        _low_watermark = low;
    }

    void cancel_reset()
    {
       // This doesn't lose data, but it instead allows new calls
       // to not throw Canceled exceptions
       std::lock_guard<std::mutex> lock(the_mutex);
       is_canceled = false;
    }
    void open() { cancel_reset(); }

    void cancel()
    {
       std::unique_lock<std::mutex> lock(the_mutex);
       if (is_canceled) throw Canceled();
       is_canceled = true;
       lock.unlock();
       the_cond.notify_all();
       _watermark_cond.notify_all();
    }
    void close() { cancel(); }

    bool is_closed() const noexcept { return is_canceled; }

    static bool is_lock_free() noexcept { return false; }
};
/** @}*/

#endif // _OC_CONCURRENT_MAP_H