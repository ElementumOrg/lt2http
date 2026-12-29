#include "memory_storage.h"

namespace lh {

bool memory_piece::is_buffered() const { return bi != -1; };

bool memory_piece::holds(int offset, int size) const {
    if (!is_buffered())
        return false;

    int const end = std::min(offset + size, length);
    for (int b = offset / lt::default_block_size; b * lt::default_block_size < end; b++) {
        if (!blocks.test(b))
            return false;
    }
    return true;
}

void memory_piece::reset() {
    bi = -1;
    blocks.reset();
}

bool memory_buffer::is_assigned() const { return pi != -1; };

void memory_buffer::reset() {
    is_used = false;
    pi = -1;
    accessed = std::chrono::system_clock::now();
    std::fill(buffer.begin(), buffer.end(), '\0');
}

memory_storage::memory_storage(lt::storage_params const &params)
    : lt::storage_interface(params.files), capacity(lh::memory_size), m_files(params.files) {
    piece_count = m_files.num_pieces();
    piece_length = m_files.piece_length();

    OATPP_LOGI("memory_storage", "Creating memory storage with size: %s, Pieces count: %d, Piece size: %s",
               humanize_bytes(capacity).c_str(), piece_count, humanize_bytes(piece_length).c_str());

    for (int i = 0; i < piece_count; i++) {
        pieces.emplace_back(i, m_files.piece_size(lt::piece_index_t(i)));
    }

    buffer_size = buffers_for_capacity();
    buffer_limit = buffer_size;
    OATPP_LOGI("memory_storage", "Using %s memory for %d buffer items", humanize_bytes(buffer_size * piece_length).c_str(), buffer_size);

    reserved_pieces.resize(piece_count + 10);
}

void memory_storage::initialize(lt::storage_error & /*ec*/) {
    std::scoped_lock guard(m_mutex);

    for (int i = int(buffers.size()); i < buffer_size; i++) {
        buffers.emplace_back(i, piece_length);
    }

    is_initialized = true;
}

int memory_storage::buffers_for_capacity() const {
    return int(std::min<std::int64_t>((capacity + piece_length - 1) / piece_length, piece_count));
}

std::int64_t memory_storage::get_memory_size() const {
    std::scoped_lock guard(m_mutex);
    return capacity;
}

void memory_storage::set_memory_size(std::int64_t s) {
    std::scoped_lock guard(m_mutex);

    if (s <= capacity)
        return;

    capacity = s;

    int prev_buffer_size = buffer_size;

    buffer_size = buffers_for_capacity();
    buffer_limit = buffer_size;
    if (prev_buffer_size == buffer_size) {
        OATPP_LOGI("memory_storage::set_memory_size", "Not increasing buffer due to same size (%s)", humanize_bytes(buffer_size).c_str());
        return;
    }

    OATPP_LOGI("memory_storage::set_memory_size", "Increasing buffer to %s buffers", humanize_bytes(buffer_size).c_str());

    for (int i = prev_buffer_size; i < buffer_size; i++) {
        buffers.emplace_back(i, piece_length);
    }
}

int memory_storage::get_buffers_count() const {
    std::scoped_lock guard(m_mutex);
    return buffer_size - int(reserved_pieces.count());
}

int memory_storage::readv(lt::span<lt::iovec_t const> bufs, lt::piece_index_t const pi, int offset, lt::open_mode_t /*mode*/,
                          lt::storage_error &ec) {
    if (!is_initialized)
        return 0;

    auto piece = static_cast<int>(pi);
    if (is_logging) {
        OATPP_LOGI("memory_storage::readv", "readv in  p: %d, off: %d", piece, offset)
    }

    std::unique_lock guard(m_mutex);

    int size = lt::bufs_size(bufs);
    if (!pieces[piece].holds(offset, size)) {
        guard.unlock();
        OATPP_LOGE("memory_storage::readv", "Not buffered piece: %d", piece)
        sync_piece(piece);

        // libtorrent ignores this error, while missing data fails the hash check and bans the peers that sent the piece
        ec.ec = boost::asio::error::operation_aborted;
        ec.operation = lt::operation_t::file_read;
        return -1;
    }

    int file_offset = offset;
    int n = 0;
    for (lt::iovec_t const &b : bufs) {
        int const to_copy = std::min(buffers[pieces[piece].bi].buffer.size() - file_offset, std::size_t(b.size()));
        memcpy(b.data(), &buffers[pieces[piece].bi].buffer[file_offset], to_copy);
        file_offset += to_copy;
        n += to_copy;
    }

    if (is_logging) {
        OATPP_LOGI("memory_storage::readv", "readv out p: %d, pl: %d, bufs: %d/%d, off: %d, bs: %d, res: %d=%d", piece,
                   pieces[piece].length, int(bufs.size()), int(bufs[0].size()), offset, int(buffers[pieces[piece].bi].buffer.size()), size,
                   n);
    }

    buffers[pieces[piece].bi].accessed = std::chrono::system_clock::now();

    return n;
}

int memory_storage::writev(lt::span<lt::iovec_t const> bufs, lt::piece_index_t const pi, int offset, lt::open_mode_t /*mode*/,
                           lt::storage_error & /*ec*/) {
    auto piece = static_cast<int>(pi);
    if (is_logging) {
        OATPP_LOGI("memory_storage::writev", "writev in  p: %d, off: %d, bufs: %d", piece, offset, int(bufs.size()));
    }

    if (!is_initialized)
        return 0;

    int size = lt::bufs_size(bufs);

    std::unique_lock guard(m_mutex);

    if (!get_write_buffer(&pieces[piece])) {
        guard.unlock();
        if (is_logging) {
            OATPP_LOGI("memory_storage::writev", "no write buffer: %d", piece);
        }

        // Not an error for libtorrent: it could have checked the hash already, and would count the piece as passed forever
        sync_piece(piece);
        return size;
    }

    int file_offset = offset;
    int n = 0;
    for (const auto &b : bufs) {
        int const to_copy = std::min(std::size_t(pieces[piece].length) - file_offset, std::size_t(b.size()));
        std::memcpy(&buffers[pieces[piece].bi].buffer[file_offset], b.data(), to_copy);

        file_offset += to_copy;
        n += to_copy;
    }

    if (is_logging) {
        OATPP_LOGI("memory_storage::writev", "writev out p: %d, pl: %d, bufs: %d / %d, req: %d, off: %d, bs: %d, res: %d=%d", piece,
                   pieces[piece].length, int(bufs.size()), int(bufs[0].size()), size, offset, int(buffers[pieces[piece].bi].buffer.size()),
                   size, n);
    }

    for (int b = offset / lt::default_block_size; b * lt::default_block_size < offset + n; b++) {
        pieces[piece].blocks.set(b);
    }
    buffers[pieces[piece].bi].accessed = std::chrono::system_clock::now();

    bool const is_full = buffer_used >= buffer_limit;
    guard.unlock();

    if (is_full) {
        trim(piece);
    }

    return n;
}

void memory_storage::rename_file(lt::file_index_t index, std::string const &new_filename, lt::storage_error &ec) {}

lt::status_t memory_storage::move_storage(std::string const & /*save_path*/, lt::move_flags_t /*flags*/, lt::storage_error & /*ec*/) {
    return lt::status_t::no_error;
}

bool memory_storage::verify_resume_data(lt::add_torrent_params const & /*rd*/,
                                        lt::aux::vector<std::string, lt::file_index_t> const & /*links*/, lt::storage_error & /*ec*/) {
    return false;
}

void memory_storage::release_files(lt::storage_error &ec) {}

void memory_storage::delete_files(lt::remove_flags_t /*options*/, lt::storage_error & /*ec*/) {}

bool memory_storage::has_any_file(lt::storage_error & /*ec*/) { return false; }

void memory_storage::set_torrent_handle(const lt::torrent_handle &th) {
    std::scoped_lock guard(m_mutex);
    m_torrent = th;
}

void memory_storage::set_file_priority(lt::aux::vector<lt::download_priority_t, lt::file_index_t> & /*prio*/, lt::storage_error & /*ec*/) {}

bool memory_storage::get_write_buffer(memory_piece *p) {
    if (p->is_buffered())
        return true;

    for (int i = 0; i < buffer_size; i++) {
        if (buffers[i].is_used) {
            continue;
        }

        if (is_logging) {
            OATPP_LOGI("memory_storage::get_buffer", "Setting buffer %d to piece %d", buffers[i].index, p->index);
        }

        buffers[i].is_used = true;
        buffers[i].pi = p->index;
        buffers[i].accessed = std::chrono::system_clock::now();

        p->bi = buffers[i].index;

        // If we are placing permanent buffer entry - we should reduce the
        // limit, to properly check for the usage.
        if (reserved_pieces.test(p->index)) {
            buffer_limit--;
        } else {
            buffer_used++;
        }

        break;
    }

    return p->is_buffered();
}

void memory_storage::trim(int pi) {
    auto const h = handle();
    std::vector<lt::download_priority_t> priorities;
    if (h.is_valid())
        priorities = h.get_piece_priorities();

    std::vector<std::pair<int, bool>> removed;
    {
        std::scoped_lock guard(m_mutex);

        while (capacity >= 0 && buffer_used >= buffer_limit) {
            if (is_logging) {
                OATPP_LOGI("memory_storage::trim", "Trimming %d to %d with reserved %d, %s", buffer_used, buffer_limit, buffer_reserved,
                           get_buffer_info().c_str());
            }

            // Pieces that no reader wants go first, then the least recently used ones
            int bi = find_last_buffer(pi, &priorities);
            bool const is_wanted = bi == -1;
            if (is_wanted)
                bi = find_last_buffer(pi, nullptr);
            if (bi == -1)
                break;

            if (is_logging) {
                OATPP_LOGI("memory_storage::trim", "Removing piece: %d, buffer: %d", buffers[bi].pi, bi);
            }
            removed.emplace_back(buffers[bi].pi, is_wanted);
            remove_piece(bi);
        }
    }

    for (auto const &[piece, is_wanted] : removed)
        sync_piece(piece, is_wanted);
}

std::string memory_storage::get_buffer_info() const {
    std::string result;

    for (auto const &buffer : buffers) {
        if (!result.empty())
            result += " ";

        result += std::to_string(buffer.index) + ":" + std::to_string(buffer.pi);
    }

    return result;
}

int memory_storage::find_last_buffer(int pi, std::vector<lt::download_priority_t> const *priorities) const {
    auto const is_unwanted = [&](int piece) { return piece < int(priorities->size()) && (*priorities)[piece] == lt::dont_download; };
    int bi = -1;
    std::chrono::time_point<std::chrono::system_clock> minTime = std::chrono::system_clock::now();

    for (auto const &buffer : buffers) {
        if (buffer.is_used && buffer.is_assigned() && !is_reserved(buffer.pi) && buffer.pi != pi &&
            (!priorities || is_unwanted(buffer.pi)) && buffer.accessed < minTime) {
            bi = buffer.index;
            minTime = buffer.accessed;
        }
    }

    return bi;
}

void memory_storage::remove_piece(int bi) {
    int pi = buffers[bi].pi;

    buffers[bi].reset();
    buffer_used--;

    if (pi != -1 && pi < piece_count)
        pieces[pi].reset();
}

lt::torrent_handle memory_storage::handle() const {
    std::scoped_lock guard(m_mutex);
    return m_torrent;
}

void memory_storage::sync_piece(int pi, bool is_disabled) {
    auto const t = handle().native_handle();
    if (!t)
        return;

    t->session().get_io_service().post([wt = std::weak_ptr<lt::torrent>(t), ws = weak_from_this(), pi, is_disabled] {
        auto const t = wt.lock();
        auto const s = ws.lock();
        if (t && s)
            static_cast<memory_storage *>(s.get())->on_sync_piece(*t, pi, is_disabled);
    });
}

void memory_storage::on_sync_piece(lt::torrent &t, int pi, bool is_disabled) {
    if (t.is_aborted() || !t.has_picker() || !t.has_storage())
        return;

    lt::piece_index_t const index(pi);
    auto &picker = t.picker();
    lt::piece_picker::downloading_piece dp;
    picker.piece_info(index, dp);

    // libtorrent counts a piece twice when it passed the hash check and gets priority 0 before it is written. The torrent
    // can become finished by that with wanted pieces missing, and would not look for peers that have them
    if (t.state() == lt::torrent_status::finished && !t.is_finished())
        t.resume_download();

    {
        std::scoped_lock guard(m_mutex);
        auto &p = pieces[pi];
        if (is_lost(picker, dp, p)) {
            // What is left of the piece is of no use
            if (p.is_buffered() && !is_reserved(pi))
                remove_piece(p.bi);
            else
                p.blocks.reset();
            picker.lock_piece(index);
        } else if (dp.writing == 0 || p.blocks.all()) {
            return;
        }
    }

    // Like torrent::piece_failed: disk threads can still hash the cached blocks of the piece, so it has to leave the cache
    // before it is downloaded again. This also waits for the writes that are not reported yet: they would mark their
    // blocks as finished after the piece is reset
    t.session().disk_thread().async_clear_piece(
        t.storage(), index,
        [wt = std::weak_ptr<lt::torrent>(t.shared_from_this()), ws = weak_from_this(), is_disabled](lt::piece_index_t i) {
            auto const t = wt.lock();
            auto const s = ws.lock();
            if (t && s)
                static_cast<memory_storage *>(s.get())->on_piece_cleared(*t, int(i), is_disabled);
        });
    t.session().deferred_submit_jobs();
}

void memory_storage::on_piece_cleared(lt::torrent &t, int pi, bool is_disabled) {
    if (t.is_aborted() || !t.has_picker())
        return;

    lt::piece_index_t const index(pi);
    auto &picker = t.picker();
    lt::piece_picker::downloading_piece dp;
    picker.piece_info(index, dp);

    {
        std::unique_lock guard(m_mutex);
        if (!is_lost(picker, dp, pieces[pi]))
            return;

        // Blocks that were requested before came in meanwhile
        if (dp.writing > 0 || pieces[pi].blocks.any()) {
            guard.unlock();
            sync_piece(pi, is_disabled);
            return;
        }
    }

    if (is_logging) {
        OATPP_LOGI("memory_storage::on_piece_cleared", "Restoring piece: %d", pi);
    }
    auto const priority = picker.piece_priority(index);
    t.reset_piece_deadline(index);
    picker.set_piece_priority(index, lt::dont_download);
    picker.we_dont_have(index);

    // Through the torrent, which starts to download again if it was finished
    if (!is_disabled)
        t.set_piece_priority(index, priority);
}

bool memory_storage::is_lost(lt::piece_picker const &picker, lt::piece_picker::downloading_piece const &dp, memory_piece const &p) {
    if (picker.have_piece(dp.index))
        return !p.blocks.all();
    if (dp.finished == 0)
        return false;

    auto const info = picker.blocks_for_piece(dp);
    for (int b = 0; b < int(p.blocks.size()); b++) {
        if (info[b].state == lt::piece_picker::block_info::state_finished && !p.blocks.test(b))
            return true;
    }
    return false;
}

void memory_storage::enable_logging() { is_logging = true; }

void memory_storage::disable_logging() { is_logging = false; }

void memory_storage::update_reserved_pieces(const std::vector<int> &pieces) {
    if (!is_initialized)
        return;

    std::scoped_lock guard(m_mutex);
    buffer_reserved = 0;
    reserved_pieces.reset();
    for (int piece : pieces) {
        reserved_pieces.set(piece);
        buffer_reserved++;
    }
}

bool memory_storage::is_reserved(int index) const {
    if (!is_initialized)
        return false;

    return reserved_pieces.test(index);
}

lt::storage_interface *memory_storage_constructor(lt::storage_params const &params, lt::file_pool & /*unused*/) {
    return new memory_storage(params);
}

} // namespace lh