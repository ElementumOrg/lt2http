#include "session.h"

#include <algorithm>
#include <boost/filesystem/operations.hpp>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <stdexcept>
#include <thread>

#include "app/application.h"
#include "app/config.h"

#include <libtorrent/alert_types.hpp>
#include <libtorrent/bdecode.hpp>
#include <libtorrent/enum_net.hpp>
#include <libtorrent/ip_filter.hpp>
#include <libtorrent/magnet_uri.hpp>
#include <libtorrent/operations.hpp>
#include <libtorrent/read_resume_data.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/session_stats.hpp>
#include <libtorrent/torrent_info.hpp>

#include <boost/algorithm/string.hpp>

#include <oatpp/core/Types.hpp>
#include <oatpp/core/base/Environment.hpp>

#include <bittorrent/reader.h>

#include <utils/exceptions.h>
#include <utils/http_client.h>
#include <utils/numbers.h>
#include <utils/path.h>
#include <utils/strings.h>

using clk = std::chrono::steady_clock;

namespace lh {

const char *const extraTrackersURLTemplate = "https://ngosang.github.io/trackerslist/trackers_%s.txt";
// clang-format off
const std::vector<std::string> defaultTrackers = {
    "http://bt.t-ru.org/ann",
    "http://bt2.t-ru.org/ann",
    "http://bt3.t-ru.org/ann",
    "http://bt4.t-ru.org/ann",
    "http://92.42.108.54:2710/announce",
    "http://tracker.grepler.com:6969/announce",
    "http://bt1.archive.org:6969/announce",
    "http://bt2.archive.org:6969/announce",
    "http://sugoi.pomf.se/announce",
    "http://tracker.pomf.se/announce",

    "udp://tracker.opentrackr.org:1337/announce",
    "udp://tracker.openbittorrent.com:80/announce",
    "udp://explodie.org:6969",
    "udp://opentor.org:2710",
    "udp://valakas.rollo.dnsabr.com:2710",
    "udp://retracker.lanta-net.ru:2710",
    "udp://9.rarbg.me:2740",
    "udp://9.rarbg.to:2790",
    "udp://tracker.uw0.xyz:6969",
    "udp://open.stealth.si:80",
    "udp://exodus.desync.com:6969",
    "udp://tracker.theoks.net:6969",
    "udp://tracker.moeking.me:6969",
    "udp://tracker.torrent.eu.org:451",
    "udp://tracker.ololosh.space:6969",
    "udp://t1.leech.ie:1337",
    "udp://inferno.demonoid.is:3391",
    "udp://mts.tvbit.co:6969",
    "udp://retracker.netbynet.ru:2710",
    "udp://edu.uifr.ru:6969",
    "udp://engplus.ru:6969",
    "udp://torrent.by:2710",
    "udp://tracker.cortexlabs.ai:5008"
};
// clang-format on

Session::Session(lh::Config &config) : m_config(config) {
    OATPP_LOGI("Session", "Starting libtorrent session");

    // Configure lt::settings_pack
    configure();

    // Start lt::session
    lt::session_params params{m_pack};
    m_nativeSession = std::make_shared<lt::session>(params, lt::session::add_default_plugins);

    // Start lt:: services
    start_services();

    start_thread("Session::consume_alerts", [this] { consume_alerts(); });
    start_thread("Session::prioritize", [this] { prioritize(); });
    start_thread("Session::natpmp", [this] { natpmp(); });
}

Session::~Session() { stop_threads(); }

void Session::stop_threads() {
    m_isClosing = true;
    m_cv.notify_all();
    for (auto &thread : m_threads) {
        if (thread.joinable())
            thread.join();
    }
}

void Session::start_thread(const char *name, std::function<void()> fn) {
    // An exception escaping a std::thread terminates the process, so log it and stop only this thread.
    m_threads.emplace_back([name, fn] {
        try {
            fn();
        } catch (const std::exception &e) {
            OATPP_LOGE(name, "Thread stopped with exception: %s", e.what())
        }
    });
}

bool Session::wait_for_abort(std::chrono::milliseconds timeout) {
    std::unique_lock lock(m_cvMutex);
    return m_cv.wait_for(lock, timeout, [this] { return is_closing(); });
}

void Session::run() {
    start_thread("Session::run", [this] {
        load_trackers();
        load_previous_torrents();
    });
}

void Session::check_directories() {
    for (auto [name, path] : {std::pair{"torrents_path", &m_config.torrents_path}, std::pair{"download_path", &m_config.download_path}}) {
        if (path->empty())
            throw lh::Exception(Fmt("Cannot start without %s setting", name));

        if (auto ec = mkpath(*path)) {
            OATPP_LOGI("Session::configure", "Failed to create %s directory at %s: %s", name, path->c_str(), ec.message().c_str());
            throw lh::Exception(ec.message());
        }
    }
}

void Session::find_ca_certificates() const {
#ifdef __linux__ // Android too. On Windows and macOS libtorrent loads the certificates of the system
    // Our OpenSSL looks for them in a folder of the build container. It loads them when the session is created, so set the file
    // even when not validating: the setting can be enabled later, without a new session.
    if (const char *env = std::getenv("SSL_CERT_FILE"); env && *env)
        return;

    // The first one is of LibreELEC and CoreELEC
    for (const char *path :
         {"/etc/ssl/cert.pem", "/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/ca-bundle.pem"}) {
        if (file_exists(path)) {
            setenv("SSL_CERT_FILE", path, 1);
            return;
        }
    }

    if (m_config.validate_https_trackers)
        OATPP_LOGW("Session::configure", "No CA certificates found, HTTPS trackers will fail while their certificates are validated")
#endif
}

void Session::configure() {
    auto user_agent = get_user_agent();
    OATPP_LOGI("Session::configure", "UserAgent: %s", user_agent.c_str())

    check_directories();

    m_pack.set_str(lt::settings_pack::user_agent, user_agent);

    // Bools
    m_pack.set_bool(lt::settings_pack::announce_to_all_tiers, true);
    m_pack.set_bool(lt::settings_pack::announce_to_all_trackers, true);
    m_pack.set_bool(lt::settings_pack::apply_ip_filter_to_trackers, false);
    // m_pack.set_bool(lt::settings_pack::lazy_bitfields, true);
    m_pack.set_bool(lt::settings_pack::no_atime_storage, true);
    m_pack.set_bool(lt::settings_pack::no_connect_privileged_ports, false);
    m_pack.set_bool(lt::settings_pack::prioritize_partial_pieces, false);
    m_pack.set_bool(lt::settings_pack::rate_limit_ip_overhead, false);
    m_pack.set_bool(lt::settings_pack::smooth_connects, false);
    m_pack.set_bool(lt::settings_pack::strict_end_game_mode, true);
    m_pack.set_bool(lt::settings_pack::upnp_ignore_nonrouters, true);
    m_pack.set_bool(lt::settings_pack::use_dht_as_fallback, false);
    m_pack.set_bool(lt::settings_pack::use_parole_mode, true);
    // m_pack.set_bool(lt::settings_pack::piece_priority_order, true);

    // Disabling services, as they are enabled by default in libtorrent
    m_pack.set_bool(lt::settings_pack::enable_upnp, false);
    m_pack.set_bool(lt::settings_pack::enable_natpmp, false);
    m_pack.set_bool(lt::settings_pack::enable_lsd, false);
    m_pack.set_bool(lt::settings_pack::enable_dht, false);

    m_pack.set_int(lt::settings_pack::listen_queue_size, 30);
    m_pack.set_int(lt::settings_pack::alert_queue_size, std::numeric_limits<int>::max() / 2);
    // libtorrent wakes all disk threads for each new disk job: many threads cost more CPU than they save. 4 is its default.
    m_pack.set_int(lt::settings_pack::aio_threads, 4);
    m_pack.set_int(lt::settings_pack::cache_size, -1);
    m_pack.set_int(lt::settings_pack::mixed_mode_algorithm, lt::settings_pack::prefer_tcp);

    // Intervals and Timeouts
    m_pack.set_int(lt::settings_pack::auto_scrape_interval, 1200);
    m_pack.set_int(lt::settings_pack::auto_scrape_min_interval, 900);
    m_pack.set_int(lt::settings_pack::min_announce_interval, 30);
    m_pack.set_int(lt::settings_pack::dht_announce_interval, 60);
    m_pack.set_int(lt::settings_pack::stop_tracker_timeout, 1);

    // Ratios
    m_pack.set_int(lt::settings_pack::seed_time_limit, 0);
    m_pack.set_int(lt::settings_pack::seed_time_ratio_limit, 0);
    m_pack.set_int(lt::settings_pack::share_ratio_limit, 0);

    // Algorithms
    m_pack.set_int(lt::settings_pack::choking_algorithm, lt::settings_pack::fixed_slots_choker);
    m_pack.set_int(lt::settings_pack::seed_choking_algorithm, lt::settings_pack::fastest_upload);

    // Sizes
    m_pack.set_int(lt::settings_pack::request_queue_time, 2);
    m_pack.set_int(lt::settings_pack::max_out_request_queue, 5000);
    m_pack.set_int(lt::settings_pack::max_allowed_in_request_queue, 5000);
    m_pack.set_int(lt::settings_pack::max_peerlist_size, 50000);
    m_pack.set_int(lt::settings_pack::dht_upload_rate_limit, 50000);
    m_pack.set_int(lt::settings_pack::max_pex_peers, 200);
    m_pack.set_int(lt::settings_pack::max_suggest_pieces, 50);
    m_pack.set_int(lt::settings_pack::whole_pieces_threshold, 10);

    m_pack.set_int(lt::settings_pack::send_buffer_low_watermark, 10 * 1024);
    m_pack.set_int(lt::settings_pack::send_buffer_watermark, 500 * 1024);
    m_pack.set_int(lt::settings_pack::send_buffer_watermark_factor, 50);

    m_pack.set_int(lt::settings_pack::download_rate_limit, 0);
    m_pack.set_int(lt::settings_pack::upload_rate_limit, 0);

    if (m_config.libtorrent_profile == lh::lt_profile_t::minimal_memory)
        m_pack = lt::min_memory_usage();
    else if (m_config.libtorrent_profile == lh::lt_profile_t::high_speed)
        m_pack = lt::high_performance_seed();

    // For Android external storage / OS-mounted NAS setups
    if (m_config.tuned_storage && !is_memory_storage()) {
        m_pack.set_bool(lt::settings_pack::use_read_cache, true);
        m_pack.set_bool(lt::settings_pack::coalesce_reads, true);
        m_pack.set_bool(lt::settings_pack::coalesce_writes, true);
        m_pack.set_int(lt::settings_pack::max_queued_disk_bytes, m_config.disk_cache_size * 1024 * 1024);
    }

    if (m_config.connections_limit > 0) {
        m_pack.set_int(lt::settings_pack::connections_limit, m_config.connections_limit);
    }

    if (m_config.conntracker_limit_auto || m_config.conntracker_limit == 0) {
        m_pack.set_int(lt::settings_pack::connection_speed, 300);
    } else {
        m_pack.set_int(lt::settings_pack::connection_speed, m_config.conntracker_limit);
    }

    // Rate limits are set by update_rate_limits(), which the prioritizer calls

    // TODO: Enable when it's working!
    // if s.config.DisableUpload {
    // 	s.Session.AddUploadExtension()
    // }

    if (!m_config.seed_forever) {
        if (m_config.share_ratio_limit > 0) {
            m_pack.set_int(lt::settings_pack::share_ratio_limit, m_config.share_ratio_limit);
        }
        if (m_config.seed_time_ratio_limit > 0) {
            m_pack.set_int(lt::settings_pack::seed_time_ratio_limit, m_config.seed_time_ratio_limit);
        }
        if (m_config.seed_time_limit > 0) {
            m_pack.set_int(lt::settings_pack::seed_time_limit, m_config.seed_time_limit * 3600);
        }
    }

    OATPP_LOGI("Session::configure", "Applying encryption settings...")
    m_pack.set_int(lt::settings_pack::allowed_enc_level, lt::settings_pack::pe_rc4);
    m_pack.set_bool(lt::settings_pack::prefer_rc4, true);

    switch (m_config.encryption_policy) {
    case encryption_type_t::enabled: // Enabled
        m_pack.set_int(lt::settings_pack::out_enc_policy, lt::settings_pack::pe_enabled);
        m_pack.set_int(lt::settings_pack::in_enc_policy, lt::settings_pack::pe_enabled);
        break;
    case lh::encryption_type_t::forced: // Forced
        m_pack.set_int(lt::settings_pack::out_enc_policy, lt::settings_pack::pe_forced);
        m_pack.set_int(lt::settings_pack::in_enc_policy, lt::settings_pack::pe_forced);
        break;
    default: // Disabled
        m_pack.set_int(lt::settings_pack::out_enc_policy, lt::settings_pack::pe_disabled);
        m_pack.set_int(lt::settings_pack::in_enc_policy, lt::settings_pack::pe_disabled);
    }

    m_pack.set_int(lt::settings_pack::proxy_type, lt::settings_pack::none);
    if (m_config.proxy_enabled && !m_config.proxy_host.empty()) {
        OATPP_LOGI("Session::configure", "Applying proxy settings...")
        switch (m_config.proxy_type) {
        case lh::proxy_type_t::socks4:
            m_pack.set_int(lt::settings_pack::proxy_type, lt::settings_pack::socks4);
            break;
        case lh::proxy_type_t::socks5:
            m_pack.set_int(lt::settings_pack::proxy_type, lt::settings_pack::socks5);
            break;
        case lh::proxy_type_t::socks5_pw:
            m_pack.set_int(lt::settings_pack::proxy_type, lt::settings_pack::socks5_pw);
            break;
        case lh::proxy_type_t::http:
            m_pack.set_int(lt::settings_pack::proxy_type, lt::settings_pack::http);
            break;
        case lh::proxy_type_t::http_pw:
            m_pack.set_int(lt::settings_pack::proxy_type, lt::settings_pack::http_pw);
            break;
        case lh::proxy_type_t::i2p_proxy:
            m_pack.set_int(lt::settings_pack::proxy_type, lt::settings_pack::i2p_proxy);
            m_pack.set_int(lt::settings_pack::i2p_port, m_config.proxy_port);
            m_pack.set_str(lt::settings_pack::i2p_hostname, m_config.proxy_host);
            m_pack.set_bool(lt::settings_pack::allow_i2p_mixed, true);
            break;
        default:
            break;
        }

        m_pack.set_int(lt::settings_pack::proxy_port, m_config.proxy_port);
        m_pack.set_str(lt::settings_pack::proxy_hostname, m_config.proxy_host);
        m_pack.set_str(lt::settings_pack::proxy_username, m_config.proxy_login);
        m_pack.set_str(lt::settings_pack::proxy_password, m_config.proxy_password);

        // Proxy files downloads
        m_pack.set_bool(lt::settings_pack::proxy_peer_connections, m_config.use_proxy_download);
        m_pack.set_bool(lt::settings_pack::proxy_hostnames, m_config.use_proxy_download);

        // Proxy Tracker connections
        m_pack.set_bool(lt::settings_pack::proxy_tracker_connections, m_config.use_proxy_tracker);
    }

    // After the profiles above, which replace the whole m_pack
    m_pack.set_bool(lt::settings_pack::validate_https_trackers, m_config.validate_https_trackers);
    find_ca_certificates();

    // Set alert_mask here so it also applies on reconfigure...
    m_pack.set_int(lt::settings_pack::alert_mask, lt::alert::error_notification | lt::alert::file_progress_notification |
                                                      lt::alert::performance_warning | lt::alert::status_notification |
                                                      lt::alert::tracker_notification | lt::alert_category::status |
                                                      lt::alert_category::port_mapping);

    if (m_config.use_libtorrent_logging) {
        m_pack.set_int(lt::settings_pack::alert_mask, lt::alert::all_categories);
    }

    OATPP_LOGI("Session::configure", "DownloadStorage: %s", storage_to_string(m_config.download_storage))
    if (is_memory_storage()) {
        std::int64_t need_size =
            std::int64_t(m_config.buffer_size) * 1024 * 1024 + std::int64_t(m_config.end_buffer_size) * 1024 * 1024 + 8 * 1024 * 1024;
        std::int64_t msize = memory_size();

        if (msize < need_size) {
            OATPP_LOGI("Session::configure", "Raising memory size (from %s) to fit all the buffer (to %s)", humanize_bytes(msize).c_str(),
                       humanize_bytes(need_size).c_str())
            msize = need_size;
            m_config.memory_size = msize / 1024 / 1024;
        }

        OATPP_LOGI("Session::configure", "Using memory size: %s", humanize_bytes(msize).c_str())

        // Set Memory storage specific settings
        m_pack.set_bool(lt::settings_pack::close_redundant_connections, false);

        m_pack.set_int(lt::settings_pack::share_ratio_limit, 0);
        m_pack.set_int(lt::settings_pack::seed_time_ratio_limit, 0);
        m_pack.set_int(lt::settings_pack::seed_time_limit, 0);

        m_pack.set_int(lt::settings_pack::active_downloads, -1);
        m_pack.set_int(lt::settings_pack::active_seeds, -1);
        m_pack.set_int(lt::settings_pack::active_limit, -1);
        m_pack.set_int(lt::settings_pack::active_tracker_limit, -1);
        m_pack.set_int(lt::settings_pack::active_dht_limit, -1);
        m_pack.set_int(lt::settings_pack::active_lsd_limit, -1);
        // m_pack.set_int(lt::settings_pack::read_cache_line_size, 0);
        // m_pack.set_int(lt::settings_pack::unchoke_slots_limit, 0);

        // m_pack.set_int(lt::settings_pack::request_timeout, 10);
        // m_pack.set_int(lt::settings_pack::peer_connect_timeout, 10);

        m_pack.set_int(lt::settings_pack::max_out_request_queue, 100000);
        m_pack.set_int(lt::settings_pack::max_allowed_in_request_queue, 100000);

        // m_pack.set_int("initial_picker_threshold", 20);
        // m_pack.set_int("share_mode_target", 1);
        m_pack.set_bool(lt::settings_pack::use_read_cache, false);
        m_pack.set_bool(lt::settings_pack::auto_sequential, false);

        // m_pack.set_int("tick_interval", 300);
        // m_pack.set_bool("strict_end_game_mode", false);

        // m_pack.set_int("disk_io_write_mode", 2);
        // m_pack.set_int("disk_io_read_mode", 2);
        m_pack.set_int(lt::settings_pack::cache_size, 0);

        // Adjust timeouts to avoid disconnect due to idling connections
        m_pack.set_int(lt::settings_pack::inactivity_timeout, 60 * 30);
        m_pack.set_int(lt::settings_pack::peer_timeout, 60 * 10);
        m_pack.set_int(lt::settings_pack::min_reconnect_time, 20);
    }

    if (m_config.listen_auto_detect_port) {
        m_config.listen_port_min = 6891;
        m_config.listen_port_max = 6899;
    }

    auto const endpoints = listen_endpoints();
    m_pack.set_str(lt::settings_pack::listen_interfaces, endpoints);
    OATPP_LOGI("Session::configure", "Listening on: %s", endpoints.c_str());

    if (!m_config.outgoing_interfaces.empty()) {
        m_pack.set_str(lt::settings_pack::outgoing_interfaces, join(m_config.outgoing_interfaces, ","));
    }
}

std::vector<std::string> Session::listen_interfaces() const {
    if (!m_config.listen_auto_detect_ip && !m_config.listen_interfaces.empty())
        return m_config.listen_interfaces;
    return {"0.0.0.0", "[::]"};
}

// Listens on the NAT-PMP mapped ports where there are any, otherwise on two random ports per interface if the range allows it.
std::string Session::listen_endpoints() {
    int const ports_per_interface = m_config.listen_port_max > m_config.listen_port_min ? 2 : 1;
    m_mapped_ports.clear();
    // New sockets come with the listen alerts
    m_listen_sockets.clear();
    std::vector<std::string> endpoints;
    for (const auto &i : listen_interfaces()) {
        bool const wildcard = i == "0.0.0.0" || i == "[::]";
        std::vector<int> ports;
        for (const auto &m : m_nat_mappings)
            if ((wildcard || m.entry == i) && std::find(ports.begin(), ports.end(), m.port) == ports.end())
                ports.push_back(m.port);
        if (ports.empty())
            for (int n = 0; n < ports_per_interface; n++)
                ports.push_back(random(m_config.listen_port_min, m_config.listen_port_max));

        for (int port : ports) {
            m_mapped_ports[port] = {};
            endpoints.push_back(i + ":" + std::to_string(port));
        }
    }
    return join(endpoints, ",");
}

void Session::reconfigure() {
    OATPP_LOGI("Session::reconfigure", "Reconfiguring libtorrent session");
    std::scoped_lock lock(m_portsMutex);
    // configure() picks new listen ports and turns all services off, start_services() turns the enabled ones back on
    delete_port_mappings();
    m_config = lh::config();
    configure();
    start_services();
}

// The caller holds m_portsMutex, or no other thread runs yet
void Session::start_services() {
    if (!m_config.disable_lsd) {
        OATPP_LOGI("Session::start_services", "Starting LSD...");
        m_pack.set_bool(lt::settings_pack::enable_lsd, true);
    }

    if (!m_config.disable_dht) {
        OATPP_LOGI("Session::start_services", "Starting DHT...");
        m_pack.set_str(lt::settings_pack::dht_bootstrap_nodes,
                       "dht.libtorrent.org:25401,router.bittorrent.com:6881,router.utorrent.com:6881,dht.transmissionbt.com:6881,"
                       "dht.aelitis.com:6881");
        m_pack.set_bool(lt::settings_pack::enable_dht, true);
    }

    if (!m_config.disable_upnp) {
        OATPP_LOGI("Session::start_services", "Starting UPNP...");
        m_pack.set_bool(lt::settings_pack::enable_upnp, true);

        // Otherwise our own NAT-PMP thread owns the mappings: libtorrent only asks the default gateway
        if (!natpmp_enabled()) {
            OATPP_LOGI("Session::start_services", "Starting NATPMP...");
            m_pack.set_bool(lt::settings_pack::enable_natpmp, true);
        }
    }

    m_nativeSession->apply_settings(m_pack);
    add_port_mappings();
}

void Session::add_port_mappings() {
    for (auto &[port, mappings] : m_mapped_ports) {
        OATPP_LOGI("Session::add_port_mappings", "Adding port mapping: %d", port);
        mappings = m_nativeSession->add_port_mapping(lt::session::tcp, port, port);
    }
}

void Session::delete_port_mappings() {
    m_port_mappings.clear();
    for (const auto &[port, mappings] : m_mapped_ports) {
        OATPP_LOGI("Session::delete_port_mappings", "Deleting port mapping for port: %d", port);
        for (auto mapping : mappings)
            m_nativeSession->delete_port_mapping(mapping);
    }
}

void Session::stop_services() {
    std::scoped_lock lock(m_portsMutex);
    if (!m_config.disable_lsd) {
        OATPP_LOGI("Session::stop_services", "Stopping LSD...");
        m_pack.set_bool(lt::settings_pack::enable_lsd, false);
    }

    if (!m_config.disable_dht) {
        OATPP_LOGI("Session::stop_services", "Stopping DHT...");
        m_pack.set_bool(lt::settings_pack::enable_dht, false);
    }

    if (!m_config.disable_upnp) {
        OATPP_LOGI("Session::stop_services", "Stopping UPNP...");
        m_pack.set_bool(lt::settings_pack::enable_upnp, false);

        OATPP_LOGI("Session::stop_services", "Stopping NATPMP...");
        m_pack.set_bool(lt::settings_pack::enable_natpmp, false);
    }

    delete_port_mappings();
    m_mapped_ports.clear();

    m_nativeSession->apply_settings(m_pack);
}

bool Session::natpmp_enabled() const { return !m_config.disable_upnp && m_config.listen_auto_detect_port; }

// Like Elementum: the gateway that does NAT-PMP (usually a VPN one) is searched for, libtorrent listens on the port it maps,
// and the mapping is renewed while lt2http runs. A failed renewal or changed listen interfaces start a new search.
void Session::natpmp() {
    std::vector<std::string> scanned;
    std::chrono::seconds delay{0};
    while (!wait_for_abort(delay)) {
        std::vector<std::string> interfaces;
        std::vector<NatMapping> mappings;
        bool enabled;
        int port_min, port_max;
        {
            std::scoped_lock lock(m_portsMutex);
            interfaces = listen_interfaces();
            mappings = m_nat_mappings;
            enabled = natpmp_enabled();
            port_min = m_config.listen_port_min;
            port_max = m_config.listen_port_max;
        }

        // A rescan request is handled here, not right away, so a port that keeps failing cannot loop the search
        bool rescan = m_natpmp_rescan.exchange(false) || !enabled || mappings.empty() || interfaces != scanned;
        for (const auto &m : mappings)
            if (!rescan && !natpmp_refresh(m, m_isClosing))
                rescan = true;

        if (rescan) {
            for (const auto &m : mappings)
                natpmp_delete(m);
            auto found = enabled ? natpmp_map(interfaces, port_min, port_max, m_isClosing) : std::vector<NatMapping>{};
            scanned = interfaces;
            if (!found.empty() || !mappings.empty())
                apply_nat_mappings(found);
            mappings = found;
        }

        // Mappings live for 60 seconds, and a VPN may come up later
        delay = std::chrono::seconds(mappings.empty() ? 300 : 45);
    }

    std::vector<NatMapping> mappings;
    {
        std::scoped_lock lock(m_portsMutex);
        mappings.swap(m_nat_mappings);
    }
    for (const auto &m : mappings)
        natpmp_delete(m);
}

void Session::apply_nat_mappings(std::vector<NatMapping> mappings) {
    std::scoped_lock lock(m_portsMutex);
    m_nat_mappings = std::move(mappings);
    // stop_services() already removed the libtorrent mappings
    if (is_closing())
        return;

    bool const upnp = !m_config.disable_upnp;
    if (upnp)
        delete_port_mappings();

    auto const endpoints = listen_endpoints();
    m_pack.set_str(lt::settings_pack::listen_interfaces, endpoints);
    lt::settings_pack pack;
    pack.set_str(lt::settings_pack::listen_interfaces, endpoints);
    m_nativeSession->apply_settings(pack);
    OATPP_LOGI("Session::natpmp", "Listening on: %s", endpoints.c_str());

    if (upnp)
        add_port_mappings();
}

void Session::consume_alerts() {
    OATPP_LOGI("Session::consume_alerts", "Starting alerts consumer thread");

    clk::time_point last_save_resume = clk::now();
    std::chrono::seconds save_resume_period{30};

    for (;;) {
        std::vector<lt::alert *> alerts;
        m_nativeSession->pop_alerts(&alerts);

        for (const lt::alert *a : alerts) {
            if (is_closing()) {
                OATPP_LOGI("Session::consume_alerts", "Stop alert processing due to closing application");
                return;
            }

            // One failing alert must not stop the alerts thread
            try {
                handle_alert(a);
            } catch (const std::exception &e) {
                OATPP_LOGE("Session::consume_alerts", "Error handling alert %s: %s", a->what(), e.what());
            }
        }

        if (wait_for_abort(std::chrono::milliseconds(500))) {
            OATPP_LOGI("Session::consume_alerts", "Stop alert processing due to closing application");
            return;
        }

        if (clk::now() - last_save_resume > save_resume_period) {
            last_save_resume = clk::now();
            trigger_resume_data();
        }

        if (m_refresh_requested)
            m_refresh_requested = false;
        else
            request_update();
    }
}

void Session::handle_alert(const lt::alert *a) {
    switch (a->type()) {
    case lt::session_stats_header_alert::alert_type:
    case lt::file_completed_alert::alert_type:
        // Ignore alert
        break;
    case lt::save_resume_data_alert::alert_type:
    case lt::save_resume_data_failed_alert::alert_type:
    case lt::dht_reply_alert::alert_type:
    case lt::tracker_announce_alert::alert_type:
    case lt::tracker_error_alert::alert_type:
    case lt::tracker_reply_alert::alert_type:
    case lt::tracker_warning_alert::alert_type:
        // Handle alert to specific torrent
        dispatch_alert(a);
        break;
    case lt::state_update_alert::alert_type:
        handle_state_update_alert(static_cast<const lt::state_update_alert *>(a));
        break;
    case lt::session_stats_alert::alert_type:
        handle_session_stats_alert(static_cast<const lt::session_stats_alert *>(a));
        break;
    case lt::metadata_received_alert::alert_type:
        handle_metadata_received_alert(static_cast<const lt::metadata_received_alert *>(a));
        break;
    case lt::listen_succeeded_alert::alert_type: {
        OATPP_LOGD("Session::consume_alerts", "Alert: %s, Message: %s", a->what(), a->message().c_str());
        handle_network_alert(a);
        // libtorrent listens on another port when it cannot bind ours, the gateway does not forward that one
        int const port = static_cast<const lt::listen_succeeded_alert *>(a)->port;
        std::scoped_lock lock(m_portsMutex);
        if (!m_nat_mappings.empty() && !m_mapped_ports.count(port)) {
            OATPP_LOGI("Session::consume_alerts", "Listening on port %d, which is not NAT-PMP mapped, searching again", port);
            m_natpmp_rescan = true;
        }
        break;
    }
    case lt::listen_failed_alert::alert_type:
    case lt::portmap_alert::alert_type:
    case lt::portmap_error_alert::alert_type:
        OATPP_LOGI("Session::consume_alerts", "Alert: %s, Message: %s", a->what(), a->message().c_str());
        handle_network_alert(a);
        break;
    default:
        OATPP_LOGD("Session::consume_alerts", "Alert: %s, Message: %s", a->what(), a->message().c_str());
    }
}

void Session::handle_network_alert(const lt::alert *a) {
    static const char *const socket_types[] = {"tcp", "tcp_ssl", "udp", "i2p", "socks5", "utp_ssl"};
    auto socket_type = [](lt::socket_type_t t) {
        auto i = std::size_t(t);
        return std::string(i < std::size(socket_types) ? socket_types[i] : "unknown");
    };
    auto transport = [](lt::portmap_transport t) { return std::string(t == lt::portmap_transport::upnp ? "UPnP" : "NAT-PMP"); };

    std::scoped_lock lock(m_portsMutex);
    // The local port of a mapping, from the mappings add_port_mappings() made
    auto local_port = [this](lt::port_mapping_t mapping) {
        for (const auto &[port, mappings] : m_mapped_ports) {
            if (std::find(mappings.begin(), mappings.end(), mapping) != mappings.end())
                return port;
        }
        return 0;
    };

    if (auto *p = lt::alert_cast<lt::listen_succeeded_alert>(a)) {
        ListenSocket socket{p->address.to_string(), p->port, socket_type(p->socket_type), ""};
        m_listen_sockets[socket.address + ":" + std::to_string(socket.port) + "/" + socket.type] = socket;
    } else if (auto *p = lt::alert_cast<lt::listen_failed_alert>(a)) {
        auto address = p->address.is_unspecified() ? std::string(p->listen_interface()) : p->address.to_string();
        ListenSocket socket{address, p->port, socket_type(p->socket_type),
                            std::string(lt::operation_name(p->op)) + ": " + p->error.message()};
        m_listen_sockets[address + ":" + std::to_string(p->port) + "/" + socket.type] = socket;
    } else if (auto *p = lt::alert_cast<lt::portmap_alert>(a)) {
        m_port_mappings[transport(p->map_transport) + "/" + std::to_string(int(p->mapping))] =
            PortMapping{transport(p->map_transport), local_port(p->mapping), p->message(), false};
    } else if (auto *p = lt::alert_cast<lt::portmap_error_alert>(a)) {
        m_port_mappings[transport(p->map_transport) + "/" + std::to_string(int(p->mapping))] =
            PortMapping{transport(p->map_transport), local_port(p->mapping), p->message(), true};
    }
}

NetworkState Session::network_state() {
    NetworkState state;
    {
        std::scoped_lock lock(m_portsMutex);
        state.listen_interfaces = m_pack.get_str(lt::settings_pack::listen_interfaces);
        for (const auto &[key, socket] : m_listen_sockets)
            state.sockets.push_back(socket);
        state.natpmp_enabled = natpmp_enabled();
        state.nat_mappings = m_nat_mappings;
        for (const auto &[key, mapping] : m_port_mappings)
            state.port_mappings.push_back(mapping);
    }

    // The web server listens on one address, or on all of them: then the IPv4 addresses of the network interfaces
    state.web_port = lh::web_port;
    if (!lh::web_interface.empty() && lh::web_interface != "0.0.0.0") {
        state.web_addresses.push_back(lh::web_interface);
    } else {
        boost::asio::io_context ios;
        lt::error_code ec;
        for (const auto &iface : lt::enum_net_interfaces(ios, ec)) {
            auto const &address = iface.interface_address;
            if (!address.is_v4() || address.is_loopback() || !(iface.flags & lt::if_flags::up))
                continue;
            if (std::find(state.web_addresses.begin(), state.web_addresses.end(), address.to_string()) == state.web_addresses.end())
                state.web_addresses.push_back(address.to_string());
        }
    }
    return state;
}

void Session::prioritize() {
    OATPP_LOGI("Session::prioritize", "Starting prioritizer thread");

    for (;;) {
        bool is_buffering = false;
        for (const auto &t : torrents()) {
            // One failing torrent must not stop the prioritizer
            try {
                t->expire_players();
                if (t->is_buffering()) {
                    is_buffering = true;
                    t->update_buffer_progress();
                } else if (t->has_readers())
                    t->prioritize();
            } catch (const std::exception &e) {
                OATPP_LOGE("Session::prioritize", "Error prioritizing torrent %s: %s", t->hash().c_str(), e.what());
            }
        }
        update_rate_limits(is_buffering);

        if (wait_for_abort(std::chrono::milliseconds(500))) {
            OATPP_LOGI("Session::prioritize", "Stop prioritizer due to closing application");
            return;
        }
    }
}

void Session::update_rate_limits(bool is_buffering) {
    std::scoped_lock lock(m_portsMutex);
    // With limit_after_buffering, buffering runs without limits
    const bool is_unlimited = m_config.limit_after_buffering && is_buffering;
    const int download = is_unlimited ? 0 : std::max(0, m_config.max_download_rate) * 1024;
    const int upload = is_unlimited ? 0 : std::max(0, m_config.max_upload_rate) * 1024;
    // m_pack has the applied limits, configure() resets them to 0
    if (download == m_pack.get_int(lt::settings_pack::download_rate_limit) &&
        upload == m_pack.get_int(lt::settings_pack::upload_rate_limit))
        return;

    OATPP_LOGI("Session::update_rate_limits", "Rate limiting download to: %d, upload to: %d (0 is unlimited)", download, upload)
    m_pack.set_int(lt::settings_pack::download_rate_limit, download);
    m_pack.set_int(lt::settings_pack::upload_rate_limit, upload);

    lt::settings_pack pack;
    pack.set_int(lt::settings_pack::download_rate_limit, download);
    pack.set_int(lt::settings_pack::upload_rate_limit, upload);
    m_nativeSession->apply_settings(std::move(pack));
}

void Session::request_update() {
    m_nativeSession->post_torrent_updates();
    m_nativeSession->post_session_stats();

    m_refresh_requested = true;
}

void Session::close() {
    OATPP_LOGI("Session::close", "Stopping libtorrent session");

    // The alerts thread is stopped first, so the resume data alerts come to save_resume_data_on_close()
    stop_threads();
    save_resume_data_on_close();

    // Stop lt:: services
    stop_services();
}

// Resume data is saved every 30 seconds, this saves the changes since then. File priorities are applied by libtorrent
// after the call that sets them, so the resume data saved by that call can miss them. Waits for the saves requested
// before too, which the stopped alerts thread did not handle: an older one written after this one would undo it.
void Session::save_resume_data_on_close() {
    auto all = torrents();
    for (const auto &torrent : all)
        torrent->save_resume_data();

    auto is_pending = [&all] {
        return std::any_of(all.begin(), all.end(), [](const std::shared_ptr<Torrent> &t) { return t->has_pending_resume_data(); });
    };
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (is_pending() && std::chrono::steady_clock::now() < deadline) {
        if (!m_nativeSession->wait_for_alert(std::chrono::seconds(1)))
            continue;

        std::vector<lt::alert *> alerts;
        m_nativeSession->pop_alerts(&alerts);
        for (const lt::alert *a : alerts) {
            if (a->type() != lt::save_resume_data_alert::alert_type && a->type() != lt::save_resume_data_failed_alert::alert_type)
                continue;
            try {
                dispatch_alert(a);
            } catch (const std::exception &e) {
                OATPP_LOGE("Session::save_resume_data_on_close", "Error saving resume data: %s", e.what());
            }
        }
    }

    if (is_pending())
        OATPP_LOGE("Session::save_resume_data_on_close", "Resume data was not saved in time");
}

void Session::load_previous_torrents() {
    if (!m_config.autoload_torrents || m_config.torrents_path.empty())
        return;

    {
        std::scoped_lock guard(m_torrentsMutex);
        m_torrents.clear();
    }

    OATPP_LOGI("Session::load_previous_torrents", "Loading previous torrents from: %s", m_config.torrents_path.c_str());
    boost::system::error_code ec;
    auto entries = list_files(m_config.torrents_path, ".torrent", ec);
    if (ec) {
        OATPP_LOGE("Session::load_previous_torrents", "Failed to list directory '%s': %s", m_config.torrents_path.c_str(),
                   ec.message().c_str());
        return;
    }

    for (const auto &[modified, file] : entries) {
        std::string path = file.string();
        try {
            add_torrent(path, m_config.autoload_torrents_paused, lh::storage_type_t::file, false,
                        std::chrono::system_clock::from_time_t(modtime_file(path)));
        } catch (std::exception &e) {
            OATPP_LOGE("Session::load_previous_torrents", "Failed to load torrent '%s': %s", path.c_str(), e.what());
        }
    }
}

void Session::load_trackers() {
    if (m_config.add_extra_trackers == lh::extra_trackers_t::none) {
        return;
    }

    OATPP_LOGD("Session::load_trackers", "Loading trackers with selection: %s", lh::extra_trackers_to_string(m_config.add_extra_trackers))
    std::vector<std::string> trackers = defaultTrackers;
    auto use_trackers = [&] {
        std::scoped_lock guard(m_extraTrackersMutex);
        m_extraTrackers = std::move(trackers);
        OATPP_LOGD("Session::load_trackers", "Using %d extra trackers", int(m_extraTrackers.size()));
    };

    if (m_config.add_extra_trackers == lh::extra_trackers_t::minimum) {
        use_trackers();
        return;
    }

    auto uri = Fmt(extraTrackersURLTemplate, extra_trackers_to_string(m_config.add_extra_trackers));
    OATPP_LOGD("Session::load_trackers", "Downloading tracker from url: %s", uri.c_str());

    auto res = do_request(uri);
    if (!res) {
        OATPP_LOGE("Session::load_trackers", "Could not download file from url '%s'. Response is null", uri.c_str());
    } else if (res->status != 200) {
        OATPP_LOGE("Session::load_trackers", "Could not download file from url '%s'. Status: %d", uri.c_str(), res->status);
    } else {
        std::istringstream ss(res->body);
        std::string line;
        while (std::getline(ss, line)) {
            boost::trim(line);
            if (!line.empty())
                trackers.push_back(line);
        }
    }

    use_trackers();
}

std::shared_ptr<Torrent> Session::add_torrent(std::string uri, bool is_paused, lh::storage_type_t st, bool is_first_time,
                                              std::chrono::time_point<std::chrono::system_clock> added_time) {
    // Trim whitespaces
    boost::trim(uri);
    if (uri.empty())
        throw lh::Exception("Empty uri parameter");

    std::string storage_description = storage_to_string(st);
    if (st == storage_type_t::automatic) {
        st = m_config.download_storage;
        storage_description += " (" + std::string(storage_to_string(st)) + ")";
    }

    OATPP_LOGI("Session::add_torrent", "Adding torrent with uri: %s, storage: %s", uri.c_str(), storage_description.c_str())

    lt::error_code ec;
    lt::add_torrent_params p;

    bool is_memory_storage = st == storage_type_t::memory;
    bool is_skip_priorities = false;
    std::string hash;

    // Check if download directory is here
    if (!is_memory_storage && m_config.download_path.empty()) {
        OATPP_LOGI("Session::add_torrent", "Skipping adding torrent due to missing download path")
        throw lh::Exception("Missing download path for using file storage");
    }

    // Check if file actually contains a magnet link
    if (uri.rfind("magnet", 0) != 0) {
        std::string file_body;

        if (load_file(uri, file_body) && file_body.rfind("magnet", 0) == 0) {
            remove_temporary_file(uri);

            uri = file_body;
        }
    }

    // Read torrent properties
    if (uri.rfind("magnet", 0) == 0) {
        // Magnet link
        lt::parse_magnet_uri(uri, p, ec);
        if (ec) {
            OATPP_LOGI("Session::add_torrent", "Failed to load torrent file with magnet '%s': %s", uri.c_str(), ec.message().c_str());
            throw lh::Exception(ec.message());
        }
        hash = to_hex(p.info_hash);
    } else {
        // Local file
        auto ti = std::make_shared<lt::torrent_info>(uri, ec);

        remove_temporary_file(uri);
        if (ec) {
            OATPP_LOGI("Session::add_torrent", "Failed to load torrent file with path '%s': %s", uri.c_str(), ec.message().c_str());
            throw lh::Exception(ec.message());
        }

        p.ti = ti;
        if (p.ti)
            hash = to_hex(p.ti->info_hash());
    }

    if (hash.empty())
        hash = to_hex(p.info_hash);

    if (is_memory_storage) {
        // Set memory size for memory_storage
        lh::memory_size = memory_size();
        p.storage = lh::memory_storage_constructor;
    } else {
        // Read fastresume files
        std::vector<char> resume_data;
        auto resume_path = resume_file(m_config.torrents_path, hash);
        if (load_file(resume_path, resume_data)) {
            lt::error_code resume_ec;
            auto resume = lt::read_resume_data(resume_data, resume_ec);
            if (resume_ec) {
                // Added without it, as a new torrent
                OATPP_LOGI("Session::add_torrent", "Failed to load resume data: %s", resume_ec.message().c_str());
            } else {
                OATPP_LOGI("Session::add_torrent", "Using resume data: %s", resume_path.c_str());
                // Resume data is saved without the info dictionary, keep the metadata of the torrent file
                if (!resume.ti)
                    resume.ti = p.ti;
                p = std::move(resume);

                is_skip_priorities = true;
            }
        }
    }

    if (ec)
        throw lh::Exception(ec.message());
    if (has_torrent(hash))
        throw lh::Exception(Fmt("Torrent with hash '%s' already exists", hash.c_str()));

    p.max_connections = get_max_connections();
    p.save_path = m_config.download_path;

    if (!is_skip_priorities)
        p.file_priorities.assign(1001, lt::dont_download);

    OATPP_LOGD("Session::add_torrent", "Loaded torrent has %d trackers", int(p.trackers.size()));
    auto is_private = p.ti ? p.ti->priv() : false;
    if (!is_private && ((m_config.modify_trackers_strategy == lh::modify_trackers_t::first_time && is_first_time) ||
                        m_config.modify_trackers_strategy == lh::modify_trackers_t::each_time)) {
        // Remove original trackers if configured so
        if (m_config.remove_original_trackers)
            p.trackers.clear();

        // Add trackers to torrent info
        std::scoped_lock guard(m_extraTrackersMutex);
        for (const auto &tracker : m_extraTrackers) {
            if (std::find(p.trackers.begin(), p.trackers.end(), tracker) == p.trackers.end())
                p.trackers.push_back(tracker);
        }

        OATPP_LOGD("Session::add_torrent", "Updated torrent info has %d trackers", int(p.trackers.size()));
    }

    OATPP_LOGD("Session::add_torrent", "Setting sequential download to: %s", !is_memory_storage ? "true" : "false");
    if (!is_memory_storage)
        p.flags |= lt::torrent_flags::sequential_download;
    else
        p.flags &= ~lt::torrent_flags::sequential_download;

    lt::torrent_handle th = m_nativeSession->add_torrent(std::move(p), ec);
    if (ec)
        throw lh::Exception(ec.message());

    if (!is_paused)
        th.resume();

    auto torrent = std::make_shared<Torrent>(m_nativeSession, th, st, added_time);

    {
        std::scoped_lock guard(m_torrentsMutex);
        m_torrents.emplace_back(torrent);
    }

    if (torrent->has_metadata())
        torrent->on_metadata_received();

    OATPP_LOGI("Session::add_torrent", "Added torrent with hash: %s", torrent->hash().c_str());

    return torrent;
}

std::vector<std::shared_ptr<Torrent>> Session::torrents() {
    std::scoped_lock guard(m_torrentsMutex);
    return m_torrents;
}

std::shared_ptr<Torrent> Session::find_torrent(const std::string &hash) const {
    std::scoped_lock guard(m_torrentsMutex);

    auto match =
        std::find_if(m_torrents.begin(), m_torrents.end(), [&hash](const std::shared_ptr<Torrent> &t) { return t->hash() == hash; });
    return match == m_torrents.end() ? nullptr : *match;
}

std::shared_ptr<Torrent> Session::get_torrent(const std::string &hash) const {
    auto torrent = find_torrent(hash);
    if (!torrent)
        throw lh::TorrentException(Fmt("Torrent with hash '%s' not found", hash.c_str()));

    return torrent;
}

bool Session::has_torrent(const std::string &hash) const { return find_torrent(hash) != nullptr; }

bool Session::remove_torrent(const std::string &hash, bool is_delete_files, bool is_delete_data) {
    // Taken out of the list first, so new requests and alerts do not find it while it is removed
    std::shared_ptr<Torrent> torrent;
    {
        std::scoped_lock guard(m_torrentsMutex);
        auto match =
            std::find_if(m_torrents.begin(), m_torrents.end(), [&hash](const std::shared_ptr<Torrent> &t) { return t->hash() == hash; });
        if (match == m_torrents.end())
            throw lh::TorrentException(Fmt("Torrent with hash '%s' not found", hash.c_str()));
        torrent = *match;
        m_torrents.erase(match);
    }

    torrent->remove(is_delete_files, is_delete_data);
    OATPP_LOGI("Session::remove_torrent", "Removed torrent with hash: %s", torrent->hash().c_str());

    return true;
}

std::string Session::get_user_agent() const {
    switch (m_config.spoof_user_agent) {
    case lh::user_agent_type_t::lt2http:
        return "lt2http/" + lh::VERSION;
    case lh::user_agent_type_t::transmission_1_9_3:
        return "Transmission/1.93";
    case lh::user_agent_type_t::transmission_2_9_2:
        return "Transmission/2.92";
    case lh::user_agent_type_t::libtorrent_1_1_0:
        return "libtorrent (Rasterbar) 1.1.0";
    case lh::user_agent_type_t::libtorrent_1_2_0:
        return "libtorrent (Rasterbar) 1.2.0";
    case lh::user_agent_type_t::bittorrent_7_4_3:
        return "BitTorrent/7.4.3";
    case lh::user_agent_type_t::bittorrent_7_5_0:
        return "BitTorrent/7.5.0";
    case lh::user_agent_type_t::utorrent_2_2_1:
        return "uTorrent/2.2.1";
    case lh::user_agent_type_t::utorrent_3_2_0:
        return "uTorrent/3.2.0";
    case lh::user_agent_type_t::utorrent_3_4_9:
        return "uTorrent/3.4.9";
    case lh::user_agent_type_t::deluge_1_3_6_0:
        return "Deluge/1.3.6.0";
    case lh::user_agent_type_t::deluge_1_3_12_0:
        return "Deluge/1.3.12.0";
    case lh::user_agent_type_t::vuze_5_7_3_0:
        return "Vuze/5.7.3.0";
    default:
        return "lt2http/" + lh::VERSION;
    }
}

int Session::get_max_connections() {
    int cpu = int(std::thread::hardware_concurrency());
    if (cpu <= 1)
        return 30;

    return 75;
}

bool Session::is_memory_storage() const { return m_config.download_storage == storage_type_t::memory; }

bool Session::is_closing() const { return m_isClosing || lh::is_closing; }

void Session::handle_state_update_alert(const lt::state_update_alert *p) {
    if (p->status.empty())
        return;

    for (const lt::torrent_status &status : p->status) {
        if (auto torrent = find_torrent(to_hex(status.info_hash)))
            torrent->update_status(status);
    }
}

void Session::handle_metadata_received_alert(const lt::metadata_received_alert *p) {
    std::string hash = to_hex(p->handle.info_hash());
    auto torrent = find_torrent(hash);
    if (!torrent)
        return;

    OATPP_LOGI("Session::handle_metadata_received_alert", "Received metadata for '%s'", hash.c_str());
    torrent->update_metadata();
}

void Session::handle_session_stats_alert(const lt::session_stats_alert *p) {
    auto counters = p->counters();

    std::scoped_lock guard(m_statsMutex);
    m_session_stats.clear();
    for (const auto &metric : lt::session_stats_metrics())
        m_session_stats[metric.name] = counters[metric.value_index];
}

void Session::dispatch_alert(const lt::alert *a) {
    if (auto torrent = find_torrent(to_hex(static_cast<const lt::torrent_alert *>(a)->handle.info_hash())))
        torrent->dispatch_alert(a);
}

void Session::remove_temporary_file(const std::string &path) {
    if (!file_exists(path))
        return;

    // Check if file has a temporary prefix to avoid removing non-temporary files.
    if (path.find("tmp_") == std::string::npos)
        return;

    OATPP_LOGI("Session::remove_temporary_file", "Removing temporary file at: %s", path.c_str());
    remove_file(path);
}

void Session::trigger_resume_data() {
    for (const auto &torrent : torrents()) {
        torrent->save_resume_data();
    }
}

lt::settings_pack Session::native_settings() const { return m_nativeSession->get_settings(); }

std::map<std::string, std::int64_t> Session::session_stats() const {
    std::scoped_lock guard(m_statsMutex);
    return m_session_stats;
}

int Session::listen_port() const { return m_nativeSession->listen_port(); }

bool Session::is_dht_running() const { return m_nativeSession->is_dht_running(); }

std::int64_t Session::memory_size() const { return std::int64_t(m_config.memory_size) * 1024 * 1024; }

bool Session::is_paused() const { return m_nativeSession->is_paused(); }

void Session::pause() { m_nativeSession->pause(); }
void Session::resume() { m_nativeSession->resume(); }

} // namespace lh
