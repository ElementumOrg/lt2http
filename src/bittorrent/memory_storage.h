#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <memory>
#include <mutex>
#include <vector>

#include <oatpp/core/base/Environment.hpp>

#include <boost/dynamic_bitset.hpp>

#include <libtorrent/aux_/path.hpp>
#include <libtorrent/aux_/session_interface.hpp>
#include <libtorrent/bencode.hpp>
#include <libtorrent/block_cache.hpp>
#include <libtorrent/entry.hpp>
#include <libtorrent/error_code.hpp>
#include <libtorrent/file.hpp>
#include <libtorrent/fwd.hpp>
#include <libtorrent/piece_picker.hpp>
#include <libtorrent/storage.hpp>
#include <libtorrent/storage_defs.hpp>
#include <libtorrent/torrent.hpp>
#include <libtorrent/torrent_handle.hpp>
#include <libtorrent/torrent_info.hpp>
#include <libtorrent/units.hpp>
#include <utility>

#include <app/config.h>

#include <utils/numbers.h>
#include <utils/strings.h>

using Bitset = boost::dynamic_bitset<>;

namespace lh {

struct memory_piece {
  public:
    int index;
    int length;

    int bi = -1;
    Bitset blocks; // blocks that the buffer holds

    memory_piece(int i, int length) : index(i), length(length), blocks((length + lt::default_block_size - 1) / lt::default_block_size) {}

    bool is_buffered() const;

    // A piece can get a new buffer after it lost the old one, so a buffer alone does not mean that the data is there.
    bool holds(int offset, int size) const;

    void reset();
};

struct memory_buffer {
  public:
    int index;
    int length;
    std::vector<char> buffer;

    int pi = -1;
    bool is_used = false;
    std::chrono::time_point<std::chrono::system_clock> accessed;

    memory_buffer(int index, int length) : index(index), length(length), buffer(length) {}

    bool is_assigned() const;

    void reset();
};

struct memory_storage : lt::storage_interface {
  private:
    // Guards everything below. The network thread takes it too, so never call a torrent_handle while holding it:
    // most of its methods wait for the network thread.
    mutable std::mutex m_mutex;

    Bitset reserved_pieces;

    std::int64_t capacity = 0;

    int piece_count = 0;
    std::int64_t piece_length = 0;
    std::vector<memory_piece> pieces;

    int buffer_size = 0;
    int buffer_limit = 0;
    int buffer_used = 0;
    int buffer_reserved = 0;
    std::vector<memory_buffer> buffers;

    lt::file_storage m_files;
    lt::torrent_handle m_torrent;

    bool is_logging = false;
    bool is_initialized = false;

    // Number of buffers that fit into capacity, at most one per piece.
    int buffers_for_capacity() const;

    // The methods below need m_mutex locked, except the ones that take a torrent and trim(), sync_piece() and handle().
    bool get_write_buffer(memory_piece *p);

    std::string get_buffer_info() const;

    // With priorities, looks only for pieces that are not wanted.
    int find_last_buffer(int pi, std::vector<lt::download_priority_t> const *priorities) const;

    // Call sync_piece() after unlocking the mutex.
    void remove_piece(int bi);

    bool is_reserved(int index) const;

    // Whether libtorrent counts on blocks that the storage does not hold.
    static bool is_lost(lt::piece_picker const &picker, lt::piece_picker::downloading_piece const &dp, memory_piece const &p);

    lt::torrent_handle handle() const;

    void trim(int pi);

    // Makes libtorrent forget a piece that it has, or has blocks of, but the storage does not hold anymore.
    // With is_disabled the piece is not downloaded again until its priority is set: there is no memory for it.
    // The piece picker belongs to the network thread, while this is called by disk threads and by readers.
    void sync_piece(int pi, bool is_disabled = false);

    // These run on the network thread.
    void on_sync_piece(lt::torrent &t, int pi, bool is_disabled);
    void on_piece_cleared(lt::torrent &t, int pi, bool is_disabled);

  public:
    explicit memory_storage(lt::storage_params const &params);

    void initialize(lt::storage_error &ec) override;

    std::int64_t get_memory_size() const;

    void set_memory_size(std::int64_t s);

    int get_buffers_count() const;

    int readv(lt::span<lt::iovec_t const> bufs, lt::piece_index_t pi, int offset, lt::open_mode_t /*mode*/, lt::storage_error &ec) override;

    int writev(lt::span<lt::iovec_t const> bufs, lt::piece_index_t pi, int offset, lt::open_mode_t /*mode*/,
               lt::storage_error &ec) override;

    void rename_file(lt::file_index_t index, std::string const &new_filename, lt::storage_error &ec) override;

    lt::status_t move_storage(std::string const & /*save_path*/, lt::move_flags_t /*flags*/, lt::storage_error & /*ec*/) override;

    bool verify_resume_data(lt::add_torrent_params const & /*rd*/, lt::aux::vector<std::string, lt::file_index_t> const & /*links*/,
                            lt::storage_error & /*ec*/) override;

    void release_files(lt::storage_error &ec) override;

    void delete_files(lt::remove_flags_t /*options*/, lt::storage_error & /*ec*/) override;

    bool has_any_file(lt::storage_error & /*ec*/) override;

    void set_torrent_handle(const lt::torrent_handle &th);

    void set_file_priority(lt::aux::vector<lt::download_priority_t, lt::file_index_t> & /*prio*/, lt::storage_error & /*ec*/) override;

    void enable_logging();

    void disable_logging();

    void update_reserved_pieces(const std::vector<int> &pieces);
};

lt::storage_interface *memory_storage_constructor(lt::storage_params const &params, lt::file_pool &);

} // namespace lh
