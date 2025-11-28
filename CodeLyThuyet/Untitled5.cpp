#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/epoll.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <signal.h>
#include <sys/mman.h>
#include <linux/filter.h>
#include <net/if.h>
#include <sys/ioctl.h>

#include <iostream>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <thread>
#include <mutex>
#include <shared_mutex>
#include <atomic>
#include <memory>
#include <chrono>
#include <array>
#include <algorithm>
#include <immintrin.h> // SIMD optimizations

// Ultra-optimized constants
constexpr int MAX_EVENTS = 32768;
constexpr int MAX_CLIENTS = 1000000;
constexpr int MAX_PACKET_SIZE = 8192;      // 8KB max UDP packet
constexpr int MAX_ROOM_SIZE = 100;
constexpr int WORKER_THREADS = std::thread::hardware_concurrency() * 4;
constexpr int IO_THREADS = std::thread::hardware_concurrency();
constexpr int CLIENT_TIMEOUT = 60; // seconds
constexpr int STATS_INTERVAL = 5;  // seconds

// Message types
enum class MsgType : uint8_t {
    JOIN_ROOM = 1,
    LEAVE_ROOM = 2,
    VIDEO_FRAME = 3,
    AUDIO_FRAME = 4,
    HEARTBEAT = 5,
    ROOM_INFO = 6
};

// Ultra-compact packet header (16 bytes, cache-line friendly)
struct __attribute__((packed)) PacketHeader {
    uint32_t magic;        // Protocol magic number
    uint8_t type;          // Message type
    uint8_t flags;         // Packet flags
    uint16_t sequence;     // Sequence number
    uint32_t room_id;      // Room ID
    uint32_t user_id;      // User ID
};

// Client endpoint info
struct ClientEndpoint {
    struct sockaddr_in addr;
    uint32_t user_id;
    uint32_t room_id;
    std::atomic<uint64_t> last_seen;
    std::atomic<uint32_t> packets_sent{0};
    std::atomic<uint32_t> bytes_sent{0};
    
    ClientEndpoint() : user_id(0), room_id(0) {
        last_seen.store(std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    }
    
    void update_activity() {
        last_seen.store(std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    }
    
    bool is_expired(uint64_t current_time) const {
        return (current_time - last_seen.load()) > CLIENT_TIMEOUT;
    }
};

// Lock-free SPSC ring buffer for packet queuing
template<typename T, size_t Size>
class SPSCRingBuffer {
    static_assert((Size & (Size - 1)) == 0, "Size must be power of 2");
    
private:
    alignas(64) std::array<T, Size> buffer;
    alignas(64) std::atomic<size_t> head{0};
    alignas(64) std::atomic<size_t> tail{0};
    
public:
    bool push(const T& item) {
        const size_t current_tail = tail.load(std::memory_order_relaxed);
        const size_t next_tail = (current_tail + 1) & (Size - 1);
        
        if (next_tail == head.load(std::memory_order_acquire)) {
            return false; // Full
        }
        
        buffer[current_tail] = item;
        tail.store(next_tail, std::memory_order_release);
        return true;
    }
    
    bool pop(T& item) {
        const size_t current_head = head.load(std::memory_order_relaxed);
        if (current_head == tail.load(std::memory_order_acquire)) {
            return false; // Empty
        }
        
        item = buffer[current_head];
        head.store((current_head + 1) & (Size - 1), std::memory_order_release);
        return true;
    }
    
    size_t size() const {
        return (tail.load() - head.load()) & (Size - 1);
    }
    
    bool empty() const {
        return head.load() == tail.load();
    }
};

// Broadcast packet structure
struct BroadcastPacket {
    PacketHeader header;
    struct sockaddr_in sender_addr;
    uint16_t data_size;
    alignas(16) char data[MAX_PACKET_SIZE - sizeof(PacketHeader) - sizeof(sockaddr_in) - sizeof(uint16_t)];
    
    BroadcastPacket() = default;
    
    BroadcastPacket(const PacketHeader& hdr, const struct sockaddr_in& addr, 
                   const char* payload, size_t payload_size)
        : header(hdr), sender_addr(addr), data_size(payload_size) {
        memcpy(data, payload, std::min(payload_size, sizeof(data)));
    }
};

// Room management with optimized broadcasting
class Room {
private:
    alignas(64) std::shared_mutex mutex;
    std::unordered_set<uint32_t> clients;
    std::atomic<uint32_t> client_count{0};
    
public:
    const uint32_t room_id;
    
    Room(uint32_t id) : room_id(id) {}
    
    bool add_client(uint32_t user_id) {
        if (client_count.load() >= MAX_ROOM_SIZE) return false;
        
        std::unique_lock<std::shared_mutex> lock(mutex);
        if (clients.insert(user_id).second) {
            client_count.fetch_add(1);
            return true;
        }
        return false;
    }
    
    bool remove_client(uint32_t user_id) {
        std::unique_lock<std::shared_mutex> lock(mutex);
        if (clients.erase(user_id)) {
            client_count.fetch_sub(1);
            return true;
        }
        return false;
    }
    
    template<typename Func>
    void for_each_client(Func&& func) const {
        std::shared_lock<std::shared_mutex> lock(mutex);
        for (uint32_t user_id : clients) {
            func(user_id);
        }
    }
    
    size_t size() const { return client_count.load(); }
    bool empty() const { return client_count.load() == 0; }
};

// High-performance UDP video server
class UDPVideoServer {
private:
    static constexpr uint32_t MAGIC_NUMBER = 0xDEADBEEF;
    
    // Network
    std::vector<int> socket_fds;
    std::vector<int> epoll_fds;
    int port;
    
    // Threading
    std::vector<std::thread> io_threads;
    std::vector<std::thread> worker_threads;
    std::atomic<bool> running{true};
    
    // Client management
    alignas(64) std::shared_mutex clients_mutex;
    std::unordered_map<uint64_t, std::unique_ptr<ClientEndpoint>> clients; // hash(ip,port) -> client
    std::unordered_map<uint32_t, uint64_t> user_to_endpoint; // user_id -> endpoint_hash
    
    // Room management  
    alignas(64) std::shared_mutex rooms_mutex;
    std::unordered_map<uint32_t, std::unique_ptr<Room>> rooms;
    
    // Packet processing queues (one per IO thread)
    std::vector<SPSCRingBuffer<BroadcastPacket, 65536>> broadcast_queues;
    
    // Statistics
    alignas(64) std::atomic<uint64_t> packets_received{0};
    alignas(64) std::atomic<uint64_t> packets_sent{0};
    alignas(64) std::atomic<uint64_t> bytes_received{0};
    alignas(64) std::atomic<uint64_t> bytes_sent{0};
    std::atomic<uint32_t> active_clients{0};
    std::atomic<uint32_t> active_rooms{0};
    std::atomic<uint32_t> next_user_id{1};
    
public:
    UDPVideoServer(int server_port) : port(server_port) {
        setup_sockets();
        setup_threads();
        
        signal(SIGPIPE, SIG_IGN);
        std::cout << "UDP Video Server initialized on port " << port 
                 << " with " << IO_THREADS << " IO threads and " 
                 << WORKER_THREADS << " worker threads" << std::endl;
    }
    
    ~UDPVideoServer() {
        cleanup();
    }
    
private:
    void setup_sockets() {
        socket_fds.resize(IO_THREADS);
        epoll_fds.resize(IO_THREADS);
        broadcast_queues.resize(IO_THREADS);
        
        for (int i = 0; i < IO_THREADS; ++i) {
            // Create UDP socket
            socket_fds[i] = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            if (socket_fds[i] < 0) {
                throw std::runtime_error("Failed to create socket");
            }
            
            // Socket optimizations
            int opt = 1;
            setsockopt(socket_fds[i], SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
            setsockopt(socket_fds[i], SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
            
            // Increase buffer sizes to maximum
            int buffer_size = 16 * 1024 * 1024; // 16MB
            setsockopt(socket_fds[i], SOL_SOCKET, SO_RCVBUF, &buffer_size, sizeof(buffer_size));
            setsockopt(socket_fds[i], SOL_SOCKET, SO_SNDBUF, &buffer_size, sizeof(buffer_size));
            
            // Bind socket
            struct sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = INADDR_ANY;
            addr.sin_port = htons(port);
            
            if (bind(socket_fds[i], (struct sockaddr*)&addr, sizeof(addr)) < 0) {
                throw std::runtime_error("Failed to bind socket " + std::to_string(i));
            }
            
            // Create epoll for this socket
            epoll_fds[i] = epoll_create1(EPOLL_CLOEXEC);
            if (epoll_fds[i] < 0) {
                throw std::runtime_error("Failed to create epoll " + std::to_string(i));
            }
            
            struct epoll_event event{};
            event.events = EPOLLIN | EPOLLET;
            event.data.fd = socket_fds[i];
            
            if (epoll_ctl(epoll_fds[i], EPOLL_CTL_ADD, socket_fds[i], &event) < 0) {
                throw std::runtime_error("Failed to add socket to epoll " + std::to_string(i));
            }
        }
    }
    
    void setup_threads() {
        // Create IO threads (one per socket)
        for (int i = 0; i < IO_THREADS; ++i) {
            io_threads.emplace_back([this, i]() {
                io_thread_worker(i);
            });
            
            // Set thread affinity for better cache locality
            cpu_set_t cpuset;
            CPU_ZERO(&cpuset);
            CPU_SET(i % std::thread::hardware_concurrency(), &cpuset);
            pthread_setaffinity_np(io_threads[i].native_handle(), sizeof(cpuset), &cpuset);
        }
        
        // Create worker threads for packet broadcasting
        for (int i = 0; i < WORKER_THREADS; ++i) {
            worker_threads.emplace_back([this, i]() {
                broadcast_worker(i);
            });
        }
    }
    
    void io_thread_worker(int thread_id) {
        struct epoll_event events[1024];
        alignas(16) char buffer[MAX_PACKET_SIZE];
        
        while (running.load(std::memory_order_relaxed)) {
            int num_events = epoll_wait(epoll_fds[thread_id], events, 1024, 1);
            
            if (num_events <= 0) {
                if (num_events < 0 && errno != EINTR) {
                    perror("epoll_wait");
                }
                continue;
            }
            
            for (int i = 0; i < num_events; ++i) {
                if (events[i].data.fd == socket_fds[thread_id]) {
                    // Process incoming packets in batch
                    process_incoming_packets(thread_id, buffer);
                }
            }
        }
    }
    
    void process_incoming_packets(int thread_id, char* buffer) {
        struct sockaddr_in client_addr{};
        socklen_t addr_len = sizeof(client_addr);
        
        // Process multiple packets in tight loop
        for (int batch = 0; batch < 1000; ++batch) {
            ssize_t bytes = recvfrom(socket_fds[thread_id], buffer, MAX_PACKET_SIZE, 
                                   MSG_DONTWAIT, (struct sockaddr*)&client_addr, &addr_len);
            
            if (bytes <= 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break; // No more packets
                }
                if (errno != EINTR) {
                    perror("recvfrom");
                }
                break;
            }
            
            if (bytes < sizeof(PacketHeader)) {
                continue; // Invalid packet
            }
            
            packets_received.fetch_add(1, std::memory_order_relaxed);
            bytes_received.fetch_add(bytes, std::memory_order_relaxed);
            
            // Process packet
            PacketHeader* header = reinterpret_cast<PacketHeader*>(buffer);
            if (header->magic != MAGIC_NUMBER) {
                continue; // Invalid magic
            }
            
            handle_packet(thread_id, header, &client_addr, 
                         buffer + sizeof(PacketHeader), bytes - sizeof(PacketHeader));
        }
    }
    
    inline void handle_packet(int thread_id, PacketHeader* header, 
                            struct sockaddr_in* client_addr, 
                            char* payload, size_t payload_size) {
        
        uint64_t endpoint_hash = hash_endpoint(*client_addr);
        
        // Update client activity
        {
            std::shared_lock<std::shared_mutex> lock(clients_mutex);
            auto it = clients.find(endpoint_hash);
            if (it != clients.end()) {
                it->second->update_activity();
            }
        }
        
        switch (static_cast<MsgType>(header->type)) {
            case MsgType::JOIN_ROOM:
                handle_join_room(endpoint_hash, *client_addr, header->room_id, header->user_id);
                break;
                
            case MsgType::LEAVE_ROOM:
                handle_leave_room(endpoint_hash, header->user_id);
                break;
                
            case MsgType::VIDEO_FRAME:
            case MsgType::AUDIO_FRAME:
                // Queue for broadcasting
                queue_broadcast(thread_id, *header, *client_addr, payload, payload_size);
                break;
                
            case MsgType::HEARTBEAT:
                // Already handled by activity update
                break;
                
            default:
                break;
        }
    }
    
    void handle_join_room(uint64_t endpoint_hash, const struct sockaddr_in& addr, 
                         uint32_t room_id, uint32_t user_id) {
        
        // Get or create client
        std::unique_ptr<ClientEndpoint> client;
        {
            std::unique_lock<std::shared_mutex> lock(clients_mutex);
            auto it = clients.find(endpoint_hash);
            if (it == clients.end()) {
                client = std::make_unique<ClientEndpoint>();
                client->addr = addr;
                client->user_id = user_id != 0 ? user_id : next_user_id.fetch_add(1);
                clients[endpoint_hash] = std::move(client);
                user_to_endpoint[clients[endpoint_hash]->user_id] = endpoint_hash;
                active_clients.fetch_add(1);
            } else {
                client = std::move(it->second);
            }
        }
        
        // Leave current room if any
        if (client->room_id != 0) {
            leave_room(client->user_id, client->room_id);
        }
        
        // Join new room
        if (join_room(client->user_id, room_id)) {
            client->room_id = room_id;
            std::cout << "User " << client->user_id << " joined room " << room_id << std::endl;
        }
        
        // Put client back
        {
            std::unique_lock<std::shared_mutex> lock(clients_mutex);
            clients[endpoint_hash] = std::move(client);
        }
    }
    
    void handle_leave_room(uint64_t endpoint_hash, uint32_t user_id) {
        std::unique_lock<std::shared_mutex> lock(clients_mutex);
        auto it = clients.find(endpoint_hash);
        if (it != clients.end() && it->second->room_id != 0) {
            leave_room(user_id, it->second->room_id);
            it->second->room_id = 0;
        }
    }
    
    bool join_room(uint32_t user_id, uint32_t room_id) {
        std::unique_lock<std::shared_mutex> lock(rooms_mutex);
        auto& room = rooms[room_id];
        if (!room) {
            room = std::make_unique<Room>(room_id);
            active_rooms.fetch_add(1);
        }
        return room->add_client(user_id);
    }
    
    void leave_room(uint32_t user_id, uint32_t room_id) {
        std::unique_lock<std::shared_mutex> lock(rooms_mutex);
        auto it = rooms.find(room_id);
        if (it != rooms.end()) {
            it->second->remove_client(user_id);
            if (it->second->empty()) {
                rooms.erase(it);
                active_rooms.fetch_sub(1);
            }
        }
    }
    
    void queue_broadcast(int thread_id, const PacketHeader& header, 
                        const struct sockaddr_in& sender_addr, 
                        const char* payload, size_t payload_size) {
        
        // Load balance across worker threads
        int worker_id = thread_id % WORKER_THREADS;
        
        BroadcastPacket packet(header, sender_addr, payload, payload_size);
        
        if (!broadcast_queues[worker_id].push(packet)) {
            // Queue full, drop packet (in production, use backpressure)
            std::cerr << "Broadcast queue " << worker_id << " full, dropping packet" << std::endl;
        }
    }
    
    void broadcast_worker(int worker_id) {
        BroadcastPacket packet;
        alignas(16) char send_buffer[MAX_PACKET_SIZE];
        
        while (running.load(std::memory_order_relaxed)) {
            bool processed_any = false;
            
            // Process packets from assigned IO threads
            for (int io_thread = worker_id; io_thread < IO_THREADS; io_thread += WORKER_THREADS) {
                while (broadcast_queues[io_thread].pop(packet)) {
                    broadcast_to_room(packet, send_buffer);
                    processed_any = true;
                }
            }
            
            if (!processed_any) {
                // No work, brief sleep
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
        }
    }
    
    void broadcast_to_room(const BroadcastPacket& packet, char* send_buffer) {
        // Find sender's room
        uint64_t sender_hash = hash_endpoint(packet.sender_addr);
        uint32_t room_id = 0;
        uint32_t sender_user_id = 0;
        
        {
            std::shared_lock<std::shared_mutex> lock(clients_mutex);
            auto it = clients.find(sender_hash);
            if (it != clients.end()) {
                room_id = it->second->room_id;
                sender_user_id = it->second->user_id;
            }
        }
        
        if (room_id == 0) return; // Sender not in room
        
        // Get room
        std::shared_ptr<Room> room;
        {
            std::shared_lock<std::shared_mutex> lock(rooms_mutex);
            auto it = rooms.find(room_id);
            if (it != rooms.end()) {
                room = std::shared_ptr<Room>(it->second.get(), [](Room*) {}); // Non-owning
            }
        }
        
        if (!room) return;
        
        // Prepare packet for sending
        size_t total_size = sizeof(PacketHeader) + packet.data_size;
        memcpy(send_buffer, &packet.header, sizeof(PacketHeader));
        memcpy(send_buffer + sizeof(PacketHeader), packet.data, packet.data_size);
        
        // Broadcast to all clients in room (except sender)
        room->for_each_client([this, sender_user_id, send_buffer, total_size](uint32_t user_id) {
            if (user_id == sender_user_id) return;
            
            // Find client endpoint
            uint64_t endpoint_hash = 0;
            struct sockaddr_in client_addr{};
            
            {
                std::shared_lock<std::shared_mutex> lock(clients_mutex);
                auto user_it = user_to_endpoint.find(user_id);
                if (user_it != user_to_endpoint.end()) {
                    endpoint_hash = user_it->second;
                    auto client_it = clients.find(endpoint_hash);
                    if (client_it != clients.end()) {
                        client_addr = client_it->second->addr;
                    }
                }
            }
            
            if (endpoint_hash != 0) {
                send_packet_to_client(client_addr, send_buffer, total_size);
            }
        });
    }
    
    void send_packet_to_client(const struct sockaddr_in& addr, const char* data, size_t size) {
        // Round-robin socket selection for load balancing
        static std::atomic<int> socket_counter{0};
        int socket_id = socket_counter.fetch_add(1) % IO_THREADS;
        
        ssize_t sent = sendto(socket_fds[socket_id], data, size, MSG_DONTWAIT,
                             (struct sockaddr*)&addr, sizeof(addr));
        
        if (sent > 0) {
            packets_sent.fetch_add(1, std::memory_order_relaxed);
            bytes_sent.fetch_add(sent, std::memory_order_relaxed);
        }
    }
    
    uint64_t hash_endpoint(const struct sockaddr_in& addr) const {
        return (static_cast<uint64_t>(addr.sin_addr.s_addr) << 32) | addr.sin_port;
    }
    
    void cleanup_inactive_clients() {
        uint64_t current_time = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        
        std::vector<uint64_t> expired_endpoints;
        std::vector<uint32_t> expired_users;
        
        {
            std::shared_lock<std::shared_mutex> lock(clients_mutex);
            for (const auto& [endpoint_hash, client] : clients) {
                if (client->is_expired(current_time)) {
                    expired_endpoints.push_back(endpoint_hash);
                    expired_users.push_back(client->user_id);
                }
            }
        }
        
        if (!expired_endpoints.empty()) {
            std::unique_lock<std::shared_mutex> lock(clients_mutex);
            for (size_t i = 0; i < expired_endpoints.size(); ++i) {
                auto client_it = clients.find(expired_endpoints[i]);
                if (client_it != clients.end()) {
                    if (client_it->second->room_id != 0) {
                        leave_room(expired_users[i], client_it->second->room_id);
                    }
                    
                    user_to_endpoint.erase(expired_users[i]);
                    clients.erase(client_it);
                    active_clients.fetch_sub(1);
                }
            }
            
            std::cout << "Cleaned up " << expired_endpoints.size() << " inactive clients" << std::endl;
        }
    }
    
    void print_statistics() {
        uint64_t rx_packets = packets_received.load();
        uint64_t tx_packets = packets_sent.load();
        uint64_t rx_bytes = bytes_received.load();
        uint64_t tx_bytes = bytes_sent.load();
        uint32_t clients_count = active_clients.load();
        uint32_t rooms_count = active_rooms.load();
        
        std::cout << "\n=== Server Statistics ===" << std::endl;
        std::cout << "Active Clients: " << clients_count << std::endl;
        std::cout << "Active Rooms: " << rooms_count << std::endl;
        std::cout << "RX: " << rx_packets << " packets, " << (rx_bytes / 1024 / 1024) << " MB" << std::endl;
        std::cout << "TX: " << tx_packets << " packets, " << (tx_bytes / 1024 / 1024) << " MB" << std::endl;
        
        // Calculate throughput
        static auto last_time = std::chrono::steady_clock::now();
        static uint64_t last_rx_packets = 0, last_tx_packets = 0;
        
        auto now = std::chrono::steady_clock::now();
        auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - last_time).count();
        
        if (elapsed > 0) {
            uint64_t rx_pps = (rx_packets - last_rx_packets) / elapsed;
            uint64_t tx_pps = (tx_packets - last_tx_packets) / elapsed;
            std::cout << "Throughput: " << rx_pps << " RX pps, " << tx_pps << " TX pps" << std::endl;
        }
        
        last_time = now;
        last_rx_packets = rx_packets;
        last_tx_packets = tx_packets;
        
        // Queue statistics
        for (int i = 0; i < WORKER_THREADS; ++i) {
            std::cout << "Queue " << i << " size: " << broadcast_queues[i].size() << std::endl;
        }
    }
    
    void cleanup() {
        running.store(false);
        
        // Join all threads
        for (auto& thread : io_threads) {
            if (thread.joinable()) thread.join();
        }
        for (auto& thread : worker_threads) {
            if (thread.joinable()) thread.join();
        }
        
        // Close sockets
        for (int fd : socket_fds) {
            if (fd >= 0) close(fd);
        }
        for (int fd : epoll_fds) {
            if (fd >= 0) close(fd);
        }
    }
    
public:
    void run() {
        std::cout << "UDP Video Server running..." << std::endl;
        
        // Statistics and cleanup thread
        std::thread maintenance_thread([this]() {
            while (running.load()) {
                std::this_thread::sleep_for(std::chrono::seconds(STATS_INTERVAL));
                cleanup_inactive_clients();
                print_statistics();
            }
        });
        
        // Main thread waits for signal
        std::this_thread::sleep_until(std::chrono::steady_clock::time_point::max());
        
        if (maintenance_thread.joinable()) {
            maintenance_thread.join();
        }
    }
    
    void stop() {
        running.store(false);
    }
};

int main(int argc, char* argv[]) {
    int port = 8080;
    if (argc > 1) {
        port = std::atoi(argv[1]);
    }
    
    try {
        UDPVideoServer server(port);
        
        // Handle signals for graceful shutdown
        std::signal(SIGINT, [](int) {
            std::cout << "\nShutting down UDP Video Server..." << std::endl;
            exit(0);
        });
        
        std::signal(SIGTERM, [](int) {
            std::cout << "\nShutting down UDP Video Server..." << std::endl;
            exit(0);
        });
        
        server.run();
        
    } catch (const std::exception& e) {
        std::cerr << "Server error: " << e.what() << std::endl;
        return 1;
    }
    
    return 0;
}