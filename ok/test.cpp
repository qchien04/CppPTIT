#include <iostream>
#include <thread>
#include <atomic>
#include <vector>
#include <unordered_map>
#include <memory>
#include <chrono>
#include <array>
#include <queue>
#include <string>
#include <functional>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include "concurrentqueue.h"
#include <csignal>

template<typename T>
class MemoryPool {
private:
    std::vector<std::unique_ptr<T[]>> blocks;
    std::atomic<T*> free_list;
    size_t block_size;
    std::atomic<size_t> allocated_count;
    std::atomic<size_t> total_allocated;
    
public:
    MemoryPool(size_t block_size = 2048) : block_size(block_size), allocated_count(0), total_allocated(0) {
        allocate_block();
    }
    
    void allocate_block() {
        auto block = std::make_unique<T[]>(block_size);
        T* block_ptr = block.get();
        
        // Link all objects in the block
        for (size_t i = 0; i < block_size - 1; ++i) {
            *reinterpret_cast<T**>(&block_ptr[i]) = &block_ptr[i + 1];
        }
        *reinterpret_cast<T**>(&block_ptr[block_size - 1]) = free_list.load();
        
        free_list.store(block_ptr);
        blocks.push_back(std::move(block));
        total_allocated.fetch_add(block_size);
    }
    
    T* acquire() {
        T* obj = free_list.load();
        while (obj && !free_list.compare_exchange_weak(obj, *reinterpret_cast<T**>(obj))) {
            // Retry with exponential backoff
            std::this_thread::yield();
        }
        
        if (!obj) {
            allocate_block();
            return acquire();
        }
        
        allocated_count.fetch_add(1);
        new(obj) T(); // Placement new
        return obj;
    }
    
    void release(T* obj) {
        if (!obj) return;
        
        obj->~T(); // Explicit destructor call
        T* old_head = free_list.load();
        do {
            *reinterpret_cast<T**>(obj) = old_head;
        } while (!free_list.compare_exchange_weak(old_head, obj));
        
        allocated_count.fetch_sub(1);
    }
    
    // Get pool statistics
    size_t get_allocated_count() const { return allocated_count.load(); }
    size_t get_total_capacity() const { return total_allocated.load(); }
};

// Forward declaration
class HighPerformanceGameServer;

// Protocol message types
enum class MessageType : uint16_t {
    // Authentication
    LOGIN_REQUEST = 1001,
    LOGIN_RESPONSE = 1002,
    REGISTER_REQUEST = 1003,
    REGISTER_RESPONSE = 1004,
    LOGOUT_REQUEST = 1005,
    LOGOUT_RESPONSE = 1006,
    
    // Room Management
    CREATE_ROOM_REQUEST = 2001,
    CREATE_ROOM_RESPONSE = 2002,
    JOIN_ROOM_REQUEST = 2003,
    JOIN_ROOM_RESPONSE = 2004,
    LEAVE_ROOM_REQUEST = 2005,
    LEAVE_ROOM_RESPONSE = 2006,
    LIST_ROOMS_REQUEST = 2007,
    LIST_ROOMS_RESPONSE = 2008,
    ROOM_STATE_UPDATE = 2009,
    
    // Game Management
    START_GAME_REQUEST = 3001,
    START_GAME_RESPONSE = 3002,
    END_GAME_REQUEST = 3003,
    END_GAME_RESPONSE = 3004,
    GAME_READY_REQUEST = 3005,
    GAME_READY_RESPONSE = 3006,
    
    // General
    HEARTBEAT = 9001,
    ERROR_RESPONSE = 9999
};

enum class ConnectionState : uint8_t {
    CONNECTING,
    CONNECTED,
    AUTHENTICATED,
    IN_ROOM,
    IN_GAME,
    DISCONNECTING,
    DISCONNECTED
};

enum class RoomState : uint8_t {
    WAITING,
    STARTING,
    IN_PROGRESS,
    FINISHED
};

// Game Session structure
struct GameSession {
    uint32_t session_id;
    std::vector<sockaddr_in> players;
    std::chrono::steady_clock::time_point created_time;
    std::chrono::steady_clock::time_point last_update;
    
    // Game-specific state would go here
    // For example: player positions, game objects, physics state, etc.
    
    GameSession() : session_id(0) {
        created_time = std::chrono::steady_clock::now();
        last_update = created_time;
    }
};

// Protocol message structure
struct ProtocolMessage {
    uint32_t length;        // Message length (big-endian)
    uint16_t type;          // Message type (big-endian)
    uint16_t sequence;      // Sequence number (big-endian)
    std::vector<uint8_t> payload;
    
    void reset() {
        length = 0;
        type = 0;
        sequence = 0;
        payload.clear();
    }
    
    void serialize(std::vector<uint8_t>& buffer) const {
        buffer.clear();
        buffer.reserve(8 + payload.size());
        
        // Length (total message size including header)
        uint32_t net_length = htonl(8 + payload.size());
        buffer.insert(buffer.end(), reinterpret_cast<const uint8_t*>(&net_length), 
                     reinterpret_cast<const uint8_t*>(&net_length) + sizeof(net_length));
        
        // Type
        uint16_t net_type = htons(type);
        buffer.insert(buffer.end(), reinterpret_cast<const uint8_t*>(&net_type), 
                     reinterpret_cast<const uint8_t*>(&net_type) + sizeof(net_type));
        
        // Sequence
        uint16_t net_sequence = htons(sequence);
        buffer.insert(buffer.end(), reinterpret_cast<const uint8_t*>(&net_sequence), 
                     reinterpret_cast<const uint8_t*>(&net_sequence) + sizeof(net_sequence));
        
        // Payload
        if (!payload.empty()) {
            buffer.insert(buffer.end(), payload.begin(), payload.end());
        }
    }
    
    bool deserialize(const uint8_t* data, size_t size) {
        if (size < 8) return false;
        
        const uint8_t* ptr = data;
        
        // Length
        length = ntohl(*reinterpret_cast<const uint32_t*>(ptr));
        ptr += sizeof(uint32_t);
        
        // Type
        type = ntohs(*reinterpret_cast<const uint16_t*>(ptr));
        ptr += sizeof(uint16_t);
        
        // Sequence
        sequence = ntohs(*reinterpret_cast<const uint16_t*>(ptr));
        ptr += sizeof(uint16_t);
        
        // Payload
        if (length > 8) {
            size_t payload_size = length - 8;
            if (size < length) return false;
            payload.assign(ptr, ptr + payload_size);
        }
        
        return true;
    }
};

// User information
struct User {
    uint32_t user_id;
    std::string username;
    std::string password_hash;
    uint32_t room_id;
    std::chrono::steady_clock::time_point last_heartbeat;
    ConnectionState state;
    
    User() : user_id(0), room_id(0), state(ConnectionState::CONNECTED) {}
};

// Room information
struct GameRoom {
    uint32_t room_id;
    std::string room_name;
    uint32_t max_players;
    uint32_t current_players;
    uint32_t owner_id;
    RoomState state;
    std::vector<uint32_t> player_list;
    std::unordered_map<std::string, std::string> settings;
    std::chrono::steady_clock::time_point created_time;
    
    GameRoom() : room_id(0), max_players(4), current_players(0), 
                 owner_id(0), state(RoomState::WAITING) {}
};

// TCP Connection
struct TCPConnection {
    int socket_fd;
    sockaddr_in client_addr;
    ConnectionState state;
    std::unique_ptr<User> user;
    
    // Buffer management
    std::vector<uint8_t> read_buffer;
    std::vector<uint8_t> write_buffer;
    size_t bytes_read;
    size_t bytes_to_write;
    size_t bytes_written;
    
    // Message parsing
    bool header_complete;
    uint32_t expected_message_length;
    
    std::chrono::steady_clock::time_point last_activity;
    uint16_t next_sequence;
    
    TCPConnection(int fd, const sockaddr_in& addr) 
        : socket_fd(fd), client_addr(addr), state(ConnectionState::CONNECTING),
          bytes_read(0), bytes_to_write(0), bytes_written(0),
          header_complete(false), expected_message_length(0),
          last_activity(std::chrono::steady_clock::now()), next_sequence(1) {
        read_buffer.reserve(8192);
        write_buffer.reserve(8192);
    }
    
    ~TCPConnection() {
        if (socket_fd >= 0) {
            close(socket_fd);
        }
    }
};

// High-performance TCP Connection Manager
class TCPConnectionManager {
private:
    int server_socket;
    int epoll_fd;
    std::atomic<bool> running;
    
    // Thread management
    std::vector<std::thread> worker_threads;
    std::vector<std::thread> logic_threads;
    
    // Connection management
    std::unordered_map<int, std::unique_ptr<TCPConnection>> connections;
    std::unordered_map<uint32_t, std::unique_ptr<User>> users;
    std::unordered_map<uint32_t, std::unique_ptr<GameRoom>> rooms;
    std::unordered_map<std::string, uint32_t> username_to_userid;
    
    // Concurrent queues for message processing
    using MessageQueue = moodycamel::ConcurrentQueue<std::pair<int, ProtocolMessage>>;
    std::vector<std::unique_ptr<MessageQueue>> message_queues;
    std::vector<moodycamel::ProducerToken> producer_tokens;
    std::vector<moodycamel::ConsumerToken> consumer_tokens;
    
    // Memory pool for messages
    MemoryPool<ProtocolMessage> message_pool;
    
    // Atomic counters
    std::atomic<uint32_t> next_user_id;
    std::atomic<uint32_t> next_room_id;
    std::atomic<uint64_t> total_connections;
    std::atomic<uint64_t> active_connections;
    std::atomic<uint64_t> messages_processed;
    std::atomic<uint64_t> messages_sent;
    
    // Configuration
    static constexpr int MAX_EVENTS = 1000;
    static constexpr int WORKER_THREAD_COUNT = 4;
    static constexpr int LOGIC_THREAD_COUNT = 2;
    static constexpr int MAX_CONNECTIONS = 10000;
    static constexpr int HEARTBEAT_TIMEOUT = 30; // seconds
    static constexpr size_t READ_BUFFER_SIZE = 8192;
    static constexpr size_t WRITE_BUFFER_SIZE = 8192;
    
    // Reference to game server for UDP communication
    HighPerformanceGameServer* game_server;
    
public:
    TCPConnectionManager(HighPerformanceGameServer* server = nullptr) 
        : server_socket(-1), epoll_fd(-1), running(false),
          next_user_id(1), next_room_id(1), total_connections(0),
          active_connections(0), messages_processed(0), messages_sent(0),
          game_server(server) {
        
        // Initialize message queues
        for (int i = 0; i < WORKER_THREAD_COUNT; ++i) {
            message_queues.push_back(std::make_unique<MessageQueue>(8192));
            producer_tokens.emplace_back(*message_queues[i]);
            consumer_tokens.emplace_back(*message_queues[i]);
        }
    }
    
    bool initialize(int port) {
        // Create TCP socket
        server_socket = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (server_socket < 0) {
            std::cerr << "Failed to create TCP socket: " << strerror(errno) << std::endl;
            return false;
        }
        
        // Set socket options
        int opt = 1;
        setsockopt(server_socket, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        setsockopt(server_socket, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
        
        // Increase socket buffer sizes
        int buffer_size = 1024 * 1024; // 1MB
        setsockopt(server_socket, SOL_SOCKET, SO_RCVBUF, &buffer_size, sizeof(buffer_size));
        setsockopt(server_socket, SOL_SOCKET, SO_SNDBUF, &buffer_size, sizeof(buffer_size));
        
        // Bind socket
        sockaddr_in server_addr{};
        server_addr.sin_family = AF_INET;
        server_addr.sin_addr.s_addr = INADDR_ANY;
        server_addr.sin_port = htons(port);
        
        if (bind(server_socket, (sockaddr*)&server_addr, sizeof(server_addr)) < 0) {
            std::cerr << "Failed to bind TCP socket: " << strerror(errno) << std::endl;
            close(server_socket);
            return false;
        }
        
        // Listen for connections
        if (listen(server_socket, SOMAXCONN) < 0) {
            std::cerr << "Failed to listen on TCP socket: " << strerror(errno) << std::endl;
            close(server_socket);
            return false;
        }
        
        // Create epoll instance
        epoll_fd = epoll_create1(EPOLL_CLOEXEC);
        if (epoll_fd < 0) {
            std::cerr << "Failed to create epoll: " << strerror(errno) << std::endl;
            close(server_socket);
            return false;
        }
        
        // Add server socket to epoll
        epoll_event event{};
        event.events = EPOLLIN | EPOLLET;
        event.data.fd = server_socket;
        
        if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, server_socket, &event) < 0) {
            std::cerr << "Failed to add server socket to epoll: " << strerror(errno) << std::endl;
            close(server_socket);
            close(epoll_fd);
            return false;
        }
        
        std::cout << "TCP Connection Manager initialized on port " << port << std::endl;
        return true;
    }
    
    void start() {
        running.store(true);
        
        // Start worker threads
        for (int i = 0; i < WORKER_THREAD_COUNT; ++i) {
            worker_threads.emplace_back(&TCPConnectionManager::worker_thread, this, i);
        }
        
        // Start logic threads
        for (int i = 0; i < LOGIC_THREAD_COUNT; ++i) {
            logic_threads.emplace_back(&TCPConnectionManager::logic_thread, this, i);
        }
        
        // Start monitoring thread
        std::thread monitor_thread(&TCPConnectionManager::monitor_thread, this);
        
        std::cout << "TCP Connection Manager started with " 
                  << WORKER_THREAD_COUNT << " worker threads and "
                  << LOGIC_THREAD_COUNT << " logic threads" << std::endl;
        
        // Main event loop
        main_event_loop();
        
        // Wait for all threads
        for (auto& t : worker_threads) t.join();
        for (auto& t : logic_threads) t.join();
        monitor_thread.join();
    }
    
    void stop() {
        running.store(false);
    }
    
    ~TCPConnectionManager() {
        stop();
        if (server_socket >= 0) close(server_socket);
        if (epoll_fd >= 0) close(epoll_fd);
    }

private:
    void main_event_loop() {
        std::array<epoll_event, MAX_EVENTS> events;
        
        while (running.load()) {
            int event_count = epoll_wait(epoll_fd, events.data(), MAX_EVENTS, 1);
            
            if (event_count < 0) {
                if (errno != EINTR) {
                    std::cerr << "Epoll wait error: " << strerror(errno) << std::endl;
                }
                continue;
            }
            
            for (int i = 0; i < event_count; ++i) {
                handle_epoll_event(events[i]);
            }
        }
    }
    
    void handle_epoll_event(const epoll_event& event) {
        if (event.data.fd == server_socket) {
            // New connection
            accept_new_connections();
        } else {
            // Client socket event
            int client_fd = event.data.fd;
            auto it = connections.find(client_fd);
            
            if (it == connections.end()) {
                // Connection not found, remove from epoll
                epoll_ctl(epoll_fd, EPOLL_CTL_DEL, client_fd, nullptr);
                close(client_fd);
                return;
            }
            
            auto& conn = it->second;
            
            if (event.events & EPOLLERR || event.events & EPOLLHUP) {
                // Error or hangup
                close_connection(client_fd);
            } else if (event.events & EPOLLIN) {
                // Data available for reading
                handle_client_read(conn.get());
            } else if (event.events & EPOLLOUT) {
                // Socket ready for writing
                handle_client_write(conn.get());
            }
        }
    }
    
    void accept_new_connections() {
        while (running.load()) {
            sockaddr_in client_addr;
            socklen_t addr_len = sizeof(client_addr);
            
            int client_fd = accept4(server_socket, (sockaddr*)&client_addr, &addr_len, 
                                   SOCK_NONBLOCK | SOCK_CLOEXEC);
            
            if (client_fd < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break; // No more connections
                }
                continue;
            }
            
            if (active_connections.load() >= MAX_CONNECTIONS) {
                std::cerr << "Max connections reached, rejecting connection" << std::endl;
                close(client_fd);
                continue;
            }
            
            // Create new connection
            auto conn = std::make_unique<TCPConnection>(client_fd, client_addr);
            
            // Add to epoll
            epoll_event event{};
            event.events = EPOLLIN | EPOLLET;
            event.data.fd = client_fd;
            
            if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, client_fd, &event) < 0) {
                std::cerr << "Failed to add client socket to epoll: " << strerror(errno) << std::endl;
                continue;
            }
            
            connections[client_fd] = std::move(conn);
            total_connections.fetch_add(1);
            active_connections.fetch_add(1);
            
            std::cout << "New TCP connection accepted: " << inet_ntoa(client_addr.sin_addr) 
                     << ":" << ntohs(client_addr.sin_port) << " (fd: " << client_fd << ")" << std::endl;
        }
    }
    
    void handle_client_read(TCPConnection* conn) {
        while (true) {
            // Ensure buffer has space
            if (conn->read_buffer.size() < conn->bytes_read + READ_BUFFER_SIZE) {
                conn->read_buffer.resize(conn->bytes_read + READ_BUFFER_SIZE);
            }
            
            ssize_t bytes = recv(conn->socket_fd, 
                               conn->read_buffer.data() + conn->bytes_read,
                               READ_BUFFER_SIZE, MSG_DONTWAIT);
            
            if (bytes < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break; // No more data
                }
                close_connection(conn->socket_fd);
                return;
            } else if (bytes == 0) {
                // Client disconnected
                close_connection(conn->socket_fd);
                return;
            }
            
            conn->bytes_read += bytes;
            conn->last_activity = std::chrono::steady_clock::now();
            
            // Process complete messages
            process_received_data(conn);
        }
    }
    
    void process_received_data(TCPConnection* conn) {
        while (conn->bytes_read > 0) {
            if (!conn->header_complete) {
                // Need at least 8 bytes for header
                if (conn->bytes_read < 8) {
                    break;
                }
                
                // Read message length
                conn->expected_message_length = ntohl(*reinterpret_cast<uint32_t*>(conn->read_buffer.data()));
                
                // Validate message length
                if (conn->expected_message_length > 1024 * 1024) { // Max 1MB message
                    std::cerr << "Message too large: " << conn->expected_message_length << std::endl;
                    close_connection(conn->socket_fd);
                    return;
                }
                
                conn->header_complete = true;
            }
            
            // Check if we have the complete message
            if (conn->bytes_read < conn->expected_message_length) {
                break;
            }
            
            // We have a complete message, parse it
            ProtocolMessage msg;
            if (msg.deserialize(conn->read_buffer.data(), conn->expected_message_length)) {
                // Distribute message to worker threads
                static std::atomic<int> worker_index(0);
                int idx = worker_index.fetch_add(1) % WORKER_THREAD_COUNT;
                
                message_queues[idx]->enqueue(producer_tokens[idx], 
                                           std::make_pair(conn->socket_fd, std::move(msg)));
                messages_processed.fetch_add(1);
            }
            
            // Remove processed message from buffer
            size_t remaining = conn->bytes_read - conn->expected_message_length;
            if (remaining > 0) {
                memmove(conn->read_buffer.data(), 
                       conn->read_buffer.data() + conn->expected_message_length, 
                       remaining);
            }
            conn->bytes_read = remaining;
            conn->header_complete = false;
            conn->expected_message_length = 0;
        }
    }
    
    void handle_client_write(TCPConnection* conn) {
        while (conn->bytes_to_write > conn->bytes_written) {
            ssize_t bytes = send(conn->socket_fd,
                               conn->write_buffer.data() + conn->bytes_written,
                               conn->bytes_to_write - conn->bytes_written,
                               MSG_DONTWAIT | MSG_NOSIGNAL);
            
            if (bytes < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break; // Would block
                }
                close_connection(conn->socket_fd);
                return;
            }
            
            conn->bytes_written += bytes;
            messages_sent.fetch_add(1);
        }
        
        // If all data sent, reset write buffer and remove EPOLLOUT
        if (conn->bytes_written >= conn->bytes_to_write) {
            conn->write_buffer.clear();
            conn->bytes_to_write = 0;
            conn->bytes_written = 0;
            
            // Modify epoll to remove EPOLLOUT
            epoll_event event{};
            event.events = EPOLLIN | EPOLLET;
            event.data.fd = conn->socket_fd;
            epoll_ctl(epoll_fd, EPOLL_CTL_MOD, conn->socket_fd, &event);
        }
    }
    
    void close_connection(int client_fd) {
        auto it = connections.find(client_fd);
        if (it != connections.end()) {
            auto& conn = it->second;
            
            // Handle user logout if authenticated
            if (conn->user) {
                handle_user_logout(conn->user->user_id);
            }
            
            epoll_ctl(epoll_fd, EPOLL_CTL_DEL, client_fd, nullptr);
            connections.erase(it);
            active_connections.fetch_sub(1);
            
            std::cout << "Connection closed (fd: " << client_fd << ")" << std::endl;
        }
    }
    
    void worker_thread(int thread_id) {
        std::array<std::pair<int, ProtocolMessage>, 256> batch;
        
        while (running.load()) {
            size_t dequeued = message_queues[thread_id]->try_dequeue_bulk(
                consumer_tokens[thread_id], batch.begin(), batch.size());
            
            if (dequeued > 0) {
                for (size_t i = 0; i < dequeued; ++i) {
                    process_message(batch[i].first, batch[i].second);
                }
            } else {
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
        }
    }
    
    void logic_thread(int thread_id) {
        auto last_cleanup = std::chrono::steady_clock::now();
        const auto cleanup_interval = std::chrono::seconds(30);
        
        while (running.load()) {
            auto now = std::chrono::steady_clock::now();
            
            if (now - last_cleanup >= cleanup_interval) {
                cleanup_inactive_connections();
                cleanup_empty_rooms();
                last_cleanup = now;
            }
            
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    }
    
    void monitor_thread() {
        auto last_check = std::chrono::steady_clock::now();
        uint64_t last_processed = 0;
        uint64_t last_sent = 0;
        
        while (running.load()) {
            std::this_thread::sleep_for(std::chrono::seconds(5));
            
            auto now = std::chrono::steady_clock::now();
            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - last_check).count();
            
            if (elapsed > 0) {
                uint64_t current_processed = messages_processed.load();
                uint64_t current_sent = messages_sent.load();
                
                uint64_t processed_rate = (current_processed - last_processed) / elapsed;
                uint64_t sent_rate = (current_sent - last_sent) / elapsed;
                
                std::cout << "TCP Manager Stats:\n"
                         << "  Active Connections: " << active_connections.load() << "\n"
                         << "  Total Connections: " << total_connections.load() << "\n"
                         << "  Active Users: " << users.size() << "\n"
                         << "  Active Rooms: " << rooms.size() << "\n"
                         << "  Messages/sec (In): " << processed_rate << "\n"
                         << "  Messages/sec (Out): " << sent_rate << "\n"
                         << std::endl;
                
                last_processed = current_processed;
                last_sent = current_sent;
            }
            
            last_check = now;
        }
    }
    
    // Message processing functions
    void process_message(int client_fd, const ProtocolMessage& msg) {
        auto it = connections.find(client_fd);
        if (it == connections.end()) return;
        
        auto& conn = it->second;
        
        switch (static_cast<MessageType>(msg.type)) {
            case MessageType::LOGIN_REQUEST:
                handle_login_request(conn.get(), msg);
                break;
            case MessageType::REGISTER_REQUEST:
                handle_register_request(conn.get(), msg);
                break;
            case MessageType::LOGOUT_REQUEST:
                handle_logout_request(conn.get(), msg);
                break;
            case MessageType::CREATE_ROOM_REQUEST:
                handle_create_room_request(conn.get(), msg);
                break;
            case MessageType::JOIN_ROOM_REQUEST:
                handle_join_room_request(conn.get(), msg);
                break;
            case MessageType::LEAVE_ROOM_REQUEST:
                handle_leave_room_request(conn.get(), msg);
                break;
            case MessageType::LIST_ROOMS_REQUEST:
                handle_list_rooms_request(conn.get(), msg);
                break;
            case MessageType::START_GAME_REQUEST:
                handle_start_game_request(conn.get(), msg);
                break;
            case MessageType::GAME_READY_REQUEST:
                handle_game_ready_request(conn.get(), msg);
                break;
            case MessageType::HEARTBEAT:
                handle_heartbeat(conn.get(), msg);
                break;
            default:
                send_error_response(conn.get(), msg.sequence, "Unknown message type");
                break;
        }
    }
    
    void handle_login_request(TCPConnection* conn, const ProtocolMessage& msg) {
        if (msg.payload.size() < 8) {
            send_error_response(conn, msg.sequence, "Invalid login request");
            return;
        }
        
        // Parse username and password (simplified)
        const char* payload = reinterpret_cast<const char*>(msg.payload.data());
        uint32_t username_len = ntohl(*reinterpret_cast<const uint32_t*>(payload));
        payload += sizeof(uint32_t);
        
        if (username_len > 255 || msg.payload.size() < 8 + username_len) {
            send_error_response(conn, msg.sequence, "Invalid username length");
            return;
        }
        
        std::string username(payload, username_len);
        payload += username_len;
        
        uint32_t password_len = ntohl(*reinterpret_cast<const uint32_t*>(payload));
        payload += sizeof(uint32_t);
        
        if (password_len > 255 || msg.payload.size() < 8 + username_len + password_len) {
            send_error_response(conn, msg.sequence, "Invalid password length");
            return;
        }
        
        std::string password(payload, password_len);
        
        // Authenticate user (simplified - in production, use proper hashing)
        auto user_it = username_to_userid.find(username);
        if (user_it == username_to_userid.end()) {
            send_login_response(conn, msg.sequence, false, 0, "User not found");
            return;
        }
        
        auto& user = users[user_it->second];
        if (user->password_hash != password) {
            send_login_response(conn, msg.sequence, false, 0, "Invalid password");
            return;
        }
        
        // Login successful
        conn->user = std::make_unique<User>(*user);
        conn->state = ConnectionState::AUTHENTICATED;
        
        send_login_response(conn, msg.sequence, true, user->user_id, "Login successful");
        
        std::cout << "User " << username << " logged in successfully" << std::endl;
    }
    
    void handle_register_request(TCPConnection* conn, const ProtocolMessage& msg) {
        // Similar to login but create new user
        if (msg.payload.size() < 8) {
            send_error_response(conn, msg.sequence, "Invalid register request");
            return;
        }
        
        const char* payload = reinterpret_cast<const char*>(msg.payload.data());
        uint32_t username_len = ntohl(*reinterpret_cast<const uint32_t*>(payload));
        payload += sizeof(uint32_t);
        
        if (username_len > 255 || msg.payload.size() < 8 + username_len) {
            send_error_response(conn, msg.sequence, "Invalid username length");
            return;
        }
        
        std::string username(payload, username_len);
        payload += username_len;
        
        uint32_t password_len = ntohl(*reinterpret_cast<const uint32_t*>(payload));
        payload += sizeof(uint32_t);
        
        if (password_len > 255 || msg.payload.size() < 8 + username_len + password_len) {
            send_error_response(conn, msg.sequence, "Invalid password length");
            return;
        }
        
        std::string password(payload, password_len);
        
        // Check if username already exists
        if (username_to_userid.find(username) != username_to_userid.end()) {
            send_register_response(conn, msg.sequence, false, 0, "Username already exists");
            return;
        }
        
        // Create new user
        auto user = std::make_unique<User>();
        user->user_id = next_user_id.fetch_add(1);
        user->username = username;
        user->password_hash = password; // In production, use proper hashing
        user->room_id = 0;
        user->state = ConnectionState::AUTHENTICATED;
        user->last_heartbeat = std::chrono::steady_clock::now();
        
        uint32_t user_id = user->user_id;
        users[user_id] = std::move(user);
        username_to_userid[username] = user_id;
        
        // Set connection user
        conn->user = std::make_unique<User>(*users[user_id]);
        conn->state = ConnectionState::AUTHENTICATED;
        
        send_register_response(conn, msg.sequence, true, user_id, "Registration successful");
        
        std::cout << "User " << username << " registered successfully with ID " << user_id << std::endl;
    }
    
    void handle_logout_request(TCPConnection* conn, const ProtocolMessage& msg) {
        if (!conn->user) {
            send_error_response(conn, msg.sequence, "Not authenticated");
            return;
        }
        
        handle_user_logout(conn->user->user_id);
        send_logout_response(conn, msg.sequence, true, "Logout successful");
        
        std::cout << "User " << conn->user->username << " logged out" << std::endl;
    }
    
    void handle_create_room_request(TCPConnection* conn, const ProtocolMessage& msg) {
        if (!conn->user || conn->state != ConnectionState::AUTHENTICATED) {
            send_error_response(conn, msg.sequence, "Not authenticated");
            return;
        }
        
        if (conn->user->room_id != 0) {
            send_error_response(conn, msg.sequence, "Already in a room");
            return;
        }
        
        if (msg.payload.size() < 8) {
            send_error_response(conn, msg.sequence, "Invalid create room request");
            return;
        }
        
        const char* payload = reinterpret_cast<const char*>(msg.payload.data());
        uint32_t room_name_len = ntohl(*reinterpret_cast<const uint32_t*>(payload));
        payload += sizeof(uint32_t);
        
        if (room_name_len > 255 || msg.payload.size() < 8 + room_name_len) {
            send_error_response(conn, msg.sequence, "Invalid room name length");
            return;
        }
        
        std::string room_name(payload, room_name_len);
        payload += room_name_len;
        
        uint32_t max_players = ntohl(*reinterpret_cast<const uint32_t*>(payload));
        
        if (max_players < 2 || max_players > 16) {
            send_error_response(conn, msg.sequence, "Invalid max players count");
            return;
        }
        
        // Create new room
        auto room = std::make_unique<GameRoom>();
        room->room_id = next_room_id.fetch_add(1);
        room->room_name = room_name;
        room->max_players = max_players;
        room->current_players = 1;
        room->owner_id = conn->user->user_id;
        room->state = RoomState::WAITING;
        room->player_list.push_back(conn->user->user_id);
        room->created_time = std::chrono::steady_clock::now();
        
        uint32_t room_id = room->room_id;
        rooms[room_id] = std::move(room);
        
        // Update user and connection state
        conn->user->room_id = room_id;
        conn->state = ConnectionState::IN_ROOM;
        users[conn->user->user_id]->room_id = room_id;
        
        send_create_room_response(conn, msg.sequence, true, room_id, "Room created successfully");
        
        std::cout << "Room " << room_name << " created by user " << conn->user->username 
                  << " with ID " << room_id << std::endl;
    }
    
    void handle_join_room_request(TCPConnection* conn, const ProtocolMessage& msg) {
        if (!conn->user || conn->state != ConnectionState::AUTHENTICATED) {
            send_error_response(conn, msg.sequence, "Not authenticated");
            return;
        }
        
        if (conn->user->room_id != 0) {
            send_error_response(conn, msg.sequence, "Already in a room");
            return;
        }
        
        if (msg.payload.size() < 4) {
            send_error_response(conn, msg.sequence, "Invalid join room request");
            return;
        }
        
        uint32_t room_id = ntohl(*reinterpret_cast<const uint32_t*>(msg.payload.data()));
        
        auto room_it = rooms.find(room_id);
        if (room_it == rooms.end()) {
            send_join_room_response(conn, msg.sequence, false, 0, "Room not found");
            return;
        }
        
        auto& room = room_it->second;
        
        if (room->current_players >= room->max_players) {
            send_join_room_response(conn, msg.sequence, false, 0, "Room is full");
            return;
        }
        
        if (room->state != RoomState::WAITING) {
            send_join_room_response(conn, msg.sequence, false, 0, "Room is not accepting players");
            return;
        }
        
        // Add player to room
        room->player_list.push_back(conn->user->user_id);
        room->current_players++;
        
        // Update user and connection state
        conn->user->room_id = room_id;
        conn->state = ConnectionState::IN_ROOM;
        users[conn->user->user_id]->room_id = room_id;
        
        send_join_room_response(conn, msg.sequence, true, room_id, "Joined room successfully");
        
        // Notify all players in room about new player
        broadcast_room_state_update(room_id);
        
        std::cout << "User " << conn->user->username << " joined room " << room_id << std::endl;
    }
    
    void handle_leave_room_request(TCPConnection* conn, const ProtocolMessage& msg) {
        if (!conn->user || conn->state != ConnectionState::IN_ROOM) {
            send_error_response(conn, msg.sequence, "Not in a room");
            return;
        }
        
        uint32_t room_id = conn->user->room_id;
        remove_player_from_room(conn->user->user_id, room_id);
        
        send_leave_room_response(conn, msg.sequence, true, "Left room successfully");
        
        std::cout << "User " << conn->user->username << " left room " << room_id << std::endl;
    }
    
    void handle_list_rooms_request(TCPConnection* conn, const ProtocolMessage& msg) {
        if (!conn->user || conn->state != ConnectionState::AUTHENTICATED) {
            send_error_response(conn, msg.sequence, "Not authenticated");
            return;
        }
        
        send_list_rooms_response(conn, msg.sequence);
    }
    
    void handle_start_game_request(TCPConnection* conn, const ProtocolMessage& msg) {
        if (!conn->user || conn->state != ConnectionState::IN_ROOM) {
            send_error_response(conn, msg.sequence, "Not in a room");
            return;
        }
        
        uint32_t room_id = conn->user->room_id;
        auto room_it = rooms.find(room_id);
        if (room_it == rooms.end()) {
            send_error_response(conn, msg.sequence, "Room not found");
            return;
        }
        
        auto& room = room_it->second;
        
        if (room->owner_id != conn->user->user_id) {
            send_error_response(conn, msg.sequence, "Only room owner can start game");
            return;
        }
        
        if (room->current_players < 2) {
            send_error_response(conn, msg.sequence, "Need at least 2 players to start");
            return;
        }
        
        if (room->state != RoomState::WAITING) {
            send_error_response(conn, msg.sequence, "Game already in progress");
            return;
        }
        
        // Start game
        room->state = RoomState::STARTING;
        
        // Notify all players about game start
        broadcast_game_start_notification(room_id);
        
        send_start_game_response(conn, msg.sequence, true, "Game starting");
        
        std::cout << "Game started in room " << room_id << " by " << conn->user->username << std::endl;
    }
    
    void handle_game_ready_request(TCPConnection* conn, const ProtocolMessage& msg) {
        if (!conn->user || conn->state != ConnectionState::IN_ROOM) {
            send_error_response(conn, msg.sequence, "Not in a room");
            return;
        }
        
        // Update connection state to in-game
        conn->state = ConnectionState::IN_GAME;
        users[conn->user->user_id]->state = ConnectionState::IN_GAME;
        
        send_game_ready_response(conn, msg.sequence, true, "Ready for game");
        
        std::cout << "User " << conn->user->username << " is ready for game" << std::endl;
    }
    
    void handle_heartbeat(TCPConnection* conn, const ProtocolMessage& msg) {
        conn->last_activity = std::chrono::steady_clock::now();
        if (conn->user) {
            conn->user->last_heartbeat = conn->last_activity;
            users[conn->user->user_id]->last_heartbeat = conn->last_activity;
        }
        
        // Send heartbeat response
        ProtocolMessage response;
        response.type = static_cast<uint16_t>(MessageType::HEARTBEAT);
        response.sequence = msg.sequence;
        response.length = 8;
        
        send_message(conn, response);
    }
    
    // Response sending functions
    void send_login_response(TCPConnection* conn, uint16_t sequence, bool success, 
                           uint32_t user_id, const std::string& message) {
        ProtocolMessage response;
        response.type = static_cast<uint16_t>(MessageType::LOGIN_RESPONSE);
        response.sequence = sequence;
        
        // Payload: success(1) + user_id(4) + message_len(4) + message
        response.payload.resize(9 + message.length());
        uint8_t* ptr = response.payload.data();
        
        *ptr++ = success ? 1 : 0;
        
        uint32_t net_user_id = htonl(user_id);
        memcpy(ptr, &net_user_id, sizeof(net_user_id));
        ptr += sizeof(net_user_id);
        
        uint32_t msg_len = htonl(message.length());
        memcpy(ptr, &msg_len, sizeof(msg_len));
        ptr += sizeof(msg_len);
        
        memcpy(ptr, message.c_str(), message.length());
        
        response.length = 8 + response.payload.size();
        send_message(conn, response);
    }
    
    void send_register_response(TCPConnection* conn, uint16_t sequence, bool success,
                              uint32_t user_id, const std::string& message) {
        ProtocolMessage response;
        response.type = static_cast<uint16_t>(MessageType::REGISTER_RESPONSE);
        response.sequence = sequence;
        
        response.payload.resize(9 + message.length());
        uint8_t* ptr = response.payload.data();
        
        *ptr++ = success ? 1 : 0;
        
        uint32_t net_user_id = htonl(user_id);
        memcpy(ptr, &net_user_id, sizeof(net_user_id));
        ptr += sizeof(net_user_id);
        
        uint32_t msg_len = htonl(message.length());
        memcpy(ptr, &msg_len, sizeof(msg_len));
        ptr += sizeof(msg_len);
        
        memcpy(ptr, message.c_str(), message.length());
        
        response.length = 8 + response.payload.size();
        send_message(conn, response);
    }
    
    void send_logout_response(TCPConnection* conn, uint16_t sequence, bool success,
                            const std::string& message) {
        ProtocolMessage response;
        response.type = static_cast<uint16_t>(MessageType::LOGOUT_RESPONSE);
        response.sequence = sequence;
        
        response.payload.resize(5 + message.length());
        uint8_t* ptr = response.payload.data();
        
        *ptr++ = success ? 1 : 0;
        
        uint32_t msg_len = htonl(message.length());
        memcpy(ptr, &msg_len, sizeof(msg_len));
        ptr += sizeof(msg_len);
        
        memcpy(ptr, message.c_str(), message.length());
        
        response.length = 8 + response.payload.size();
        send_message(conn, response);
    }
    
    void send_create_room_response(TCPConnection* conn, uint16_t sequence, bool success,
                                 uint32_t room_id, const std::string& message) {
        ProtocolMessage response;
        response.type = static_cast<uint16_t>(MessageType::CREATE_ROOM_RESPONSE);
        response.sequence = sequence;
        
        response.payload.resize(9 + message.length());
        uint8_t* ptr = response.payload.data();
        
        *ptr++ = success ? 1 : 0;
        
        uint32_t net_room_id = htonl(room_id);
        memcpy(ptr, &net_room_id, sizeof(net_room_id));
        ptr += sizeof(net_room_id);
        
        uint32_t msg_len = htonl(message.length());
        memcpy(ptr, &msg_len, sizeof(msg_len));
        ptr += sizeof(msg_len);
        
        memcpy(ptr, message.c_str(), message.length());
        
        response.length = 8 + response.payload.size();
        send_message(conn, response);
    }
    
    void send_join_room_response(TCPConnection* conn, uint16_t sequence, bool success,
                               uint32_t room_id, const std::string& message) {
        ProtocolMessage response;
        response.type = static_cast<uint16_t>(MessageType::JOIN_ROOM_RESPONSE);
        response.sequence = sequence;
        
        response.payload.resize(9 + message.length());
        uint8_t* ptr = response.payload.data();
        
        *ptr++ = success ? 1 : 0;
        
        uint32_t net_room_id = htonl(room_id);
        memcpy(ptr, &net_room_id, sizeof(net_room_id));
        ptr += sizeof(net_room_id);
        
        uint32_t msg_len = htonl(message.length());
        memcpy(ptr, &msg_len, sizeof(msg_len));
        ptr += sizeof(msg_len);
        
        memcpy(ptr, message.c_str(), message.length());
        
        response.length = 8 + response.payload.size();
        send_message(conn, response);
    }
    
    void send_leave_room_response(TCPConnection* conn, uint16_t sequence, bool success,
                                const std::string& message) {
        ProtocolMessage response;
        response.type = static_cast<uint16_t>(MessageType::LEAVE_ROOM_RESPONSE);
        response.sequence = sequence;
        
        response.payload.resize(5 + message.length());
        uint8_t* ptr = response.payload.data();
        
        *ptr++ = success ? 1 : 0;
        
        uint32_t msg_len = htonl(message.length());
        memcpy(ptr, &msg_len, sizeof(msg_len));
        ptr += sizeof(msg_len);
        
        memcpy(ptr, message.c_str(), message.length());
        
        response.length = 8 + response.payload.size();
        send_message(conn, response);
    }
    
    void send_list_rooms_response(TCPConnection* conn, uint16_t sequence) {
        ProtocolMessage response;
        response.type = static_cast<uint16_t>(MessageType::LIST_ROOMS_RESPONSE);
        response.sequence = sequence;
        
        // Calculate payload size
        size_t payload_size = 4; // room count
        for (const auto& room_pair : rooms) {
            const auto& room = room_pair.second;
            if (room->state == RoomState::WAITING) {
                payload_size += 4 + 4 + room->room_name.length() + 4 + 4 + 1; // room_id + name_len + name + current + max + state
            }
        }
        
        response.payload.resize(payload_size);
        uint8_t* ptr = response.payload.data();
        
        // Count available rooms
        uint32_t room_count = 0;
        for (const auto& room_pair : rooms) {
            if (room_pair.second->state == RoomState::WAITING) {
                room_count++;
            }
        }
        
        uint32_t net_count = htonl(room_count);
        memcpy(ptr, &net_count, sizeof(net_count));
        ptr += sizeof(net_count);
        
        // Add room info
        for (const auto& room_pair : rooms) {
            const auto& room = room_pair.second;
            if (room->state != RoomState::WAITING) continue;
            
            uint32_t net_room_id = htonl(room->room_id);
            memcpy(ptr, &net_room_id, sizeof(net_room_id));
            ptr += sizeof(net_room_id);
            
            uint32_t name_len = htonl(room->room_name.length());
            memcpy(ptr, &name_len, sizeof(name_len));
            ptr += sizeof(name_len);
            
            memcpy(ptr, room->room_name.c_str(), room->room_name.length());
            ptr += room->room_name.length();
            
            uint32_t net_current = htonl(room->current_players);
            memcpy(ptr, &net_current, sizeof(net_current));
            ptr += sizeof(net_current);
            
            uint32_t net_max = htonl(room->max_players);
            memcpy(ptr, &net_max, sizeof(net_max));
            ptr += sizeof(net_max);
            
            *ptr++ = static_cast<uint8_t>(room->state);
        }
        
        response.length = 8 + response.payload.size();
        send_message(conn, response);
    }
    
    void send_start_game_response(TCPConnection* conn, uint16_t sequence, bool success,
                                const std::string& message) {
        ProtocolMessage response;
        response.type = static_cast<uint16_t>(MessageType::START_GAME_RESPONSE);
        response.sequence = sequence;
        
        response.payload.resize(5 + message.length());
        uint8_t* ptr = response.payload.data();
        
        *ptr++ = success ? 1 : 0;
        
        uint32_t msg_len = htonl(message.length());
        memcpy(ptr, &msg_len, sizeof(msg_len));
        ptr += sizeof(msg_len);
        
        memcpy(ptr, message.c_str(), message.length());
        
        response.length = 8 + response.payload.size();
        send_message(conn, response);
    }
    
    void send_game_ready_response(TCPConnection* conn, uint16_t sequence, bool success,
                                const std::string& message) {
        ProtocolMessage response;
        response.type = static_cast<uint16_t>(MessageType::GAME_READY_RESPONSE);
        response.sequence = sequence;
        
        response.payload.resize(5 + message.length());
        uint8_t* ptr = response.payload.data();
        
        *ptr++ = success ? 1 : 0;
        
        uint32_t msg_len = htonl(message.length());
        memcpy(ptr, &msg_len, sizeof(msg_len));
        ptr += sizeof(msg_len);
        
        memcpy(ptr, message.c_str(), message.length());
        
        response.length = 8 + response.payload.size();
        send_message(conn, response);
    }
    
    void send_error_response(TCPConnection* conn, uint16_t sequence, const std::string& error) {
        ProtocolMessage response;
        response.type = static_cast<uint16_t>(MessageType::ERROR_RESPONSE);
        response.sequence = sequence;
        
        response.payload.resize(4 + error.length());
        uint8_t* ptr = response.payload.data();
        
        uint32_t error_len = htonl(error.length());
        memcpy(ptr, &error_len, sizeof(error_len));
        ptr += sizeof(error_len);
        
        memcpy(ptr, error.c_str(), error.length());
        
        response.length = 8 + response.payload.size();
        send_message(conn, response);
    }
    
    void send_message(TCPConnection* conn, const ProtocolMessage& msg) {
        std::vector<uint8_t> buffer;
        msg.serialize(buffer);
        
        // Add to write buffer
        if (conn->write_buffer.size() < conn->bytes_to_write + buffer.size()) {
            conn->write_buffer.resize(conn->bytes_to_write + buffer.size());
        }
        
        memcpy(conn->write_buffer.data() + conn->bytes_to_write, buffer.data(), buffer.size());
        conn->bytes_to_write += buffer.size();
        
        // Add EPOLLOUT to epoll events
        epoll_event event{};
        event.events = EPOLLIN | EPOLLOUT | EPOLLET;
        event.data.fd = conn->socket_fd;
        epoll_ctl(epoll_fd, EPOLL_CTL_MOD, conn->socket_fd, &event);
    }
    
    // Utility functions
    void handle_user_logout(uint32_t user_id) {
        auto user_it = users.find(user_id);
        if (user_it == users.end()) return;
        
        auto& user = user_it->second;
        
        // Remove from room if in one
        if (user->room_id != 0) {
            remove_player_from_room(user_id, user->room_id);
        }
        
        // Remove from username mapping
        username_to_userid.erase(user->username);
        
        // Remove user
        users.erase(user_it);
    }
    
    void remove_player_from_room(uint32_t user_id, uint32_t room_id) {
        auto room_it = rooms.find(room_id);
        if (room_it == rooms.end()) return;
        
        auto& room = room_it->second;
        
        // Remove player from list
        auto player_it = std::find(room->player_list.begin(), room->player_list.end(), user_id);
        if (player_it != room->player_list.end()) {
            room->player_list.erase(player_it);
            room->current_players--;
        }
        
        // Update user state
        auto user_it = users.find(user_id);
        if (user_it != users.end()) {
            user_it->second->room_id = 0;
            user_it->second->state = ConnectionState::AUTHENTICATED;
        }
        
        // If room is empty or owner left, clean up room
        if (room->current_players == 0 || room->owner_id == user_id) {
            rooms.erase(room_it);
        } else {
            // Assign new owner if needed
            if (room->owner_id == user_id && !room->player_list.empty()) {
                room->owner_id = room->player_list[0];
            }
            
            // Notify remaining players
            broadcast_room_state_update(room_id);
        }
    }
    
    void broadcast_room_state_update(uint32_t room_id) {
        auto room_it = rooms.find(room_id);
        if (room_it == rooms.end()) return;
        
        auto& room = room_it->second;
        
        ProtocolMessage update;
        update.type = static_cast<uint16_t>(MessageType::ROOM_STATE_UPDATE);
        update.sequence = 0;
        
        // Build room state payload
        size_t payload_size = 4 + 4 + room->room_name.length() + 4 + 4 + 1 + 4; // basic info + player count
        for (uint32_t player_id : room->player_list) {
            auto user_it = users.find(player_id);
            if (user_it != users.end()) {
                payload_size += 4 + 4 + user_it->second->username.length(); // player_id + name_len + name
            }
        }
        
        update.payload.resize(payload_size);
        uint8_t* ptr = update.payload.data();
        
        // Room ID
        uint32_t net_room_id = htonl(room->room_id);
        memcpy(ptr, &net_room_id, sizeof(net_room_id));
        ptr += sizeof(net_room_id);
        
        // Room name
        uint32_t name_len = htonl(room->room_name.length());
        memcpy(ptr, &name_len, sizeof(name_len));
        ptr += sizeof(name_len);
        memcpy(ptr, room->room_name.c_str(), room->room_name.length());
        ptr += room->room_name.length();
        
        // Player counts
        uint32_t net_current = htonl(room->current_players);
        memcpy(ptr, &net_current, sizeof(net_current));
        ptr += sizeof(net_current);
        
        uint32_t net_max = htonl(room->max_players);
        memcpy(ptr, &net_max, sizeof(net_max));
        ptr += sizeof(net_max);
        
        // Room state
        *ptr++ = static_cast<uint8_t>(room->state);
        
        // Player list
        uint32_t player_count = htonl(room->player_list.size());
        memcpy(ptr, &player_count, sizeof(player_count));
        ptr += sizeof(player_count);
        
        for (uint32_t player_id : room->player_list) {
            auto user_it = users.find(player_id);
            if (user_it != users.end()) {
                uint32_t net_player_id = htonl(player_id);
                memcpy(ptr, &net_player_id, sizeof(net_player_id));
                ptr += sizeof(net_player_id);
                
                uint32_t username_len = htonl(user_it->second->username.length());
                memcpy(ptr, &username_len, sizeof(username_len));
                ptr += sizeof(username_len);
                
                memcpy(ptr, user_it->second->username.c_str(), user_it->second->username.length());
                ptr += user_it->second->username.length();
            }
        }
        
        update.length = 8 + update.payload.size();
        
        // Send to all players in room
        for (uint32_t player_id : room->player_list) {
            // Find connection for this player
            for (const auto& conn_pair : connections) {
                if (conn_pair.second->user && conn_pair.second->user->user_id == player_id) {
                    send_message(conn_pair.second.get(), update);
                    break;
                }
            }
        }
    }
    
    void broadcast_game_start_notification(uint32_t room_id) {
        auto room_it = rooms.find(room_id);
        if (room_it == rooms.end()) return;
        
        auto& room = room_it->second;
        
        ProtocolMessage notification;
        notification.type = static_cast<uint16_t>(MessageType::START_GAME_REQUEST);
        notification.sequence = 0;
        notification.payload.resize(4);
        
        uint32_t net_room_id = htonl(room_id);
        memcpy(notification.payload.data(), &net_room_id, sizeof(net_room_id));
        
        notification.length = 8 + notification.payload.size();
        
        // Send to all players in room
        for (uint32_t player_id : room->player_list) {
            // Find connection for this player
            for (const auto& conn_pair : connections) {
                if (conn_pair.second->user && conn_pair.second->user->user_id == player_id) {
                    send_message(conn_pair.second.get(), notification);
                    break;
                }
            }
        }
    }
    
    void cleanup_inactive_connections() {
        auto now = std::chrono::steady_clock::now();
        std::vector<int> to_close;
        
        for (const auto& conn_pair : connections) {
            const auto& conn = conn_pair.second;
            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                now - conn->last_activity).count();
            
            if (elapsed > HEARTBEAT_TIMEOUT) {
                to_close.push_back(conn->socket_fd);
            }
        }
        
        for (int fd : to_close) {
            std::cout << "Closing inactive connection (fd: " << fd << ")" << std::endl;
            close_connection(fd);
        }
    }
    
    void cleanup_empty_rooms() {
        std::vector<uint32_t> to_remove;
        
        for (const auto& room_pair : rooms) {
            if (room_pair.second->current_players == 0) {
                to_remove.push_back(room_pair.first);
            }
        }
        
        for (uint32_t room_id : to_remove) {
            std::cout << "Removing empty room " << room_id << std::endl;
            rooms.erase(room_id);
        }
    }
    
    // Public interface methods
public:
    void broadcast_to_room(uint32_t room_id, const ProtocolMessage& msg) {
        auto room_it = rooms.find(room_id);
        if (room_it == rooms.end()) return;
        
        auto& room = room_it->second;
        
        for (uint32_t player_id : room->player_list) {
            for (const auto& conn_pair : connections) {
                if (conn_pair.second->user && conn_pair.second->user->user_id == player_id) {
                    send_message(conn_pair.second.get(), msg);
                    break;
                }
            }
        }
    }
    
    void broadcast_to_all(const ProtocolMessage& msg) {
        for (const auto& conn_pair : connections) {
            if (conn_pair.second->state == ConnectionState::AUTHENTICATED ||
                conn_pair.second->state == ConnectionState::IN_ROOM ||
                conn_pair.second->state == ConnectionState::IN_GAME) {
                send_message(conn_pair.second.get(), msg);
            }
        }
    }
    
    std::vector<uint32_t> get_room_players(uint32_t room_id) {
        auto room_it = rooms.find(room_id);
        if (room_it != rooms.end()) {
            return room_it->second->player_list;
        }
        return {};
    }
    
    bool is_user_in_room(uint32_t user_id, uint32_t room_id) {
        auto user_it = users.find(user_id);
        return user_it != users.end() && user_it->second->room_id == room_id;
    }
    
    ConnectionState get_user_state(uint32_t user_id) {
        auto user_it = users.find(user_id);
        if (user_it != users.end()) {
            return user_it->second->state;
        }
        return ConnectionState::DISCONNECTED;
    }
    
    size_t get_active_connections() const {
        return active_connections.load();
    }
    
    size_t get_total_connections() const {
        return total_connections.load();
    }
    
    size_t get_active_users() const {
        return users.size();
    }
    
    size_t get_active_rooms() const {
        return rooms.size();
    }
    
    uint64_t get_messages_processed() const {
        return messages_processed.load();
    }
    
    uint64_t get_messages_sent() const {
        return messages_sent.load();
    }
};

// High-Performance Game Server class (forward declaration completion)
class HighPerformanceGameServer {
private:
    std::unique_ptr<TCPConnectionManager> tcp_manager;
    
    // UDP components for real-time game data
    int udp_socket;
    int udp_epoll_fd;
    std::atomic<bool> running;
    
    // UDP worker threads
    std::vector<std::thread> udp_workers;
    static constexpr int UDP_WORKER_COUNT = 2;
    static constexpr int MAX_UDP_EVENTS = 500;
    static constexpr size_t UDP_BUFFER_SIZE = 1500; // MTU size
    
    // Game state management
    std::unordered_map<uint32_t, std::unique_ptr<GameSession>> game_sessions;
    std::atomic<uint32_t> next_session_id;
    
    // Performance monitoring
    std::atomic<uint64_t> udp_packets_received;
    std::atomic<uint64_t> udp_packets_sent;
    
public:
    HighPerformanceGameServer() 
        : udp_socket(-1), udp_epoll_fd(-1), running(false),
          next_session_id(1), udp_packets_received(0), udp_packets_sent(0) {
        tcp_manager = std::make_unique<TCPConnectionManager>(this);
    }
    
    bool initialize(int tcp_port, int udp_port) {
        // Initialize TCP manager
        if (!tcp_manager->initialize(tcp_port)) {
            std::cerr << "Failed to initialize TCP manager" << std::endl;
            return false;
        }
        
        // Initialize UDP socket
        udp_socket = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (udp_socket < 0) {
            std::cerr << "Failed to create UDP socket: " << strerror(errno) << std::endl;
            return false;
        }
        
        // Set UDP socket options
        int opt = 1;
        setsockopt(udp_socket, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        setsockopt(udp_socket, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
        
        // Bind UDP socket
        sockaddr_in udp_addr{};
        udp_addr.sin_family = AF_INET;
        udp_addr.sin_addr.s_addr = INADDR_ANY;
        udp_addr.sin_port = htons(udp_port);
        
        if (bind(udp_socket, (sockaddr*)&udp_addr, sizeof(udp_addr)) < 0) {
            std::cerr << "Failed to bind UDP socket: " << strerror(errno) << std::endl;
            close(udp_socket);
            return false;
        }
        
        // Create UDP epoll
        udp_epoll_fd = epoll_create1(EPOLL_CLOEXEC);
        if (udp_epoll_fd < 0) {
            std::cerr << "Failed to create UDP epoll: " << strerror(errno) << std::endl;
            close(udp_socket);
            return false;
        }
        
        // Add UDP socket to epoll
        epoll_event event{};
        event.events = EPOLLIN | EPOLLET;
        event.data.fd = udp_socket;
        
        if (epoll_ctl(udp_epoll_fd, EPOLL_CTL_ADD, udp_socket, &event) < 0) {
            std::cerr << "Failed to add UDP socket to epoll: " << strerror(errno) << std::endl;
            close(udp_socket);
            close(udp_epoll_fd);
            return false;
        }
        
        std::cout << "Game Server initialized on TCP:" << tcp_port 
                  << " UDP:" << udp_port << std::endl;
        return true;
    }
    
    void start() {
        running.store(true);
        
        // Start UDP workers
        for (int i = 0; i < UDP_WORKER_COUNT; ++i) {
            udp_workers.emplace_back(&HighPerformanceGameServer::udp_worker_thread, this, i);
        }
        
        // Start TCP manager in separate thread
        std::thread tcp_thread([this]() {
            tcp_manager->start();
        });
        
        std::cout << "High-Performance Game Server started" << std::endl;
        
        // Main UDP event loop
        udp_event_loop();
        
        // Wait for threads
        tcp_thread.join();
        for (auto& worker : udp_workers) {
            worker.join();
        }
    }
    
    void stop() {
        running.store(false);
        tcp_manager->stop();
    }
    
    ~HighPerformanceGameServer() {
        stop();
        if (udp_socket >= 0) close(udp_socket);
        if (udp_epoll_fd >= 0) close(udp_epoll_fd);
    }

private:
    void udp_event_loop() {
        std::array<epoll_event, MAX_UDP_EVENTS> events;
        
        while (running.load()) {
            int event_count = epoll_wait(udp_epoll_fd, events.data(), MAX_UDP_EVENTS, 1);
            
            if (event_count < 0) {
                if (errno != EINTR) {
                    std::cerr << "UDP epoll wait error: " << strerror(errno) << std::endl;
                }
                continue;
            }
            
            for (int i = 0; i < event_count; ++i) {
                if (events[i].data.fd == udp_socket && (events[i].events & EPOLLIN)) {
                    handle_udp_packets();
                }
            }
        }
    }
    
    void handle_udp_packets() {
        std::array<uint8_t, UDP_BUFFER_SIZE> buffer;
        sockaddr_in client_addr;
        socklen_t addr_len = sizeof(client_addr);
        
        while (running.load()) {
            ssize_t bytes = recvfrom(udp_socket, buffer.data(), buffer.size(), 
                                   MSG_DONTWAIT, (sockaddr*)&client_addr, &addr_len);
            
            if (bytes < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break; // No more packets
                }
                continue;
            }
            
            if (bytes > 0) {
                udp_packets_received.fetch_add(1);
                process_udp_packet(buffer.data(), bytes, client_addr);
            }
        }
    }
    
    void process_udp_packet(const uint8_t* data, size_t size, const sockaddr_in& client_addr) {
        // Basic UDP packet processing
        if (size < 8) return; // Minimum header size
        
        // Extract basic header info
        uint32_t session_id = ntohl(*reinterpret_cast<const uint32_t*>(data));
        uint32_t packet_type = ntohl(*reinterpret_cast<const uint32_t*>(data + 4));
        
        // Find game session
        auto session_it = game_sessions.find(session_id);
        if (session_it == game_sessions.end()) {
            // Session not found, might be a new session request
            if (packet_type == 1) { // JOIN_SESSION packet type
                create_game_session(session_id, client_addr);
            }
            return;
        }
        
        // Process packet in game session
        // This would be implemented based on specific game requirements
        // For now, just echo back the packet
        sendto(udp_socket, data, size, MSG_DONTWAIT, 
               (sockaddr*)&client_addr, sizeof(client_addr));
        udp_packets_sent.fetch_add(1);
    }
    
    void udp_worker_thread(int worker_id) {
        // UDP worker threads can be used for game logic processing
        // This is a placeholder implementation
        while (running.load()) {
            // Process game sessions
            for (auto& session_pair : game_sessions) {
                // Update game state, physics, etc.
                // This would be game-specific implementation
            }
            
            std::this_thread::sleep_for(std::chrono::milliseconds(16)); // ~60 FPS
        }
    }
    
    void create_game_session(uint32_t session_id, const sockaddr_in& client_addr) {
        auto session = std::make_unique<GameSession>();
        session->session_id = session_id;
        session->created_time = std::chrono::steady_clock::now();
        
        game_sessions[session_id] = std::move(session);
        
        std::cout << "Created new game session " << session_id 
                  << " for client " << inet_ntoa(client_addr.sin_addr) << std::endl;
    }

public:
    // Public interface for TCP manager integration
    TCPConnectionManager* get_tcp_manager() { return tcp_manager.get(); }
    
    void print_statistics() {
        std::cout << "\n=== Game Server Statistics ===" << std::endl;
        std::cout << "TCP Connections: " << tcp_manager->get_active_connections() << std::endl;
        std::cout << "Total Users: " << tcp_manager->get_active_users() << std::endl;
        std::cout << "Active Rooms: " << tcp_manager->get_active_rooms() << std::endl;
        std::cout << "TCP Messages Processed: " << tcp_manager->get_messages_processed() << std::endl;
        std::cout << "TCP Messages Sent: " << tcp_manager->get_messages_sent() << std::endl;
        std::cout << "UDP Packets Received: " << udp_packets_received.load() << std::endl;
        std::cout << "UDP Packets Sent: " << udp_packets_sent.load() << std::endl;
        std::cout << "Game Sessions: " << game_sessions.size() << std::endl;
        std::cout << "==============================\n" << std::endl;
    }
};


// Usage example and main function
int main(int argc, char* argv[]) {
    if (argc != 3) {
        std::cout << "Usage: " << argv[0] << " <tcp_port> <udp_port>" << std::endl;
        return 1;
    }
    
    int tcp_port = std::atoi(argv[1]);
    int udp_port = std::atoi(argv[2]);
    
    if (tcp_port <= 0 || tcp_port > 65535 || udp_port <= 0 || udp_port > 65535) {
        std::cerr << "Invalid port numbers" << std::endl;
        return 1;
    }
    
    HighPerformanceGameServer server;
    
    if (!server.initialize(tcp_port, udp_port)) {
        std::cerr << "Failed to initialize server" << std::endl;
        return 1;
    }
    
    // Handle signals for graceful shutdown
    std::signal(SIGINT, [](int) {
        std::cout << "\nShutting down server..." << std::endl;
        // Server will be stopped when it goes out of scope
    });
    
    std::signal(SIGTERM, [](int) {
        std::cout << "\nShutting down server..." << std::endl;
    });
    
    // Start statistics thread
    std::thread stats_thread([&server]() {
        while (true) {
            std::this_thread::sleep_for(std::chrono::seconds(30));
            server.print_statistics();
        }
    });
    
    // Start the server
    server.start();
    
    return 0;
}