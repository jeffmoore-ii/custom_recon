using namespace std;

#include <iostream>
#include <cstring>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netinet/ip_icmp.h>
#include <unistd.h>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <queue>
#include <vector>
#include <filesystem>
#include <fstream>
#include <atomic>
#include <chrono>

// Simple thread-safe queue for uint32_t IPs (host-order)
class IPQueue {
public:
    void push(uint32_t v) {
        unique_lock<mutex> lk(m_);
        q_.push(v);
        cv_.notify_one();
    }
    bool pop(uint32_t &out) {
        unique_lock<mutex> lk(m_);
        while (q_.empty() && !closed_) cv_.wait(lk);
        if (q_.empty()) return false;
        out = q_.front(); q_.pop();
        return true;
    }
    void close() { unique_lock<mutex> lk(m_); closed_ = true; cv_.notify_all(); }
    bool empty() { unique_lock<mutex> lk(m_); return q_.empty(); }
private:
    queue<uint32_t> q_;
    mutex m_;
    condition_variable cv_;
    bool closed_ = false;
};

static IPQueue ipQueue;
static atomic<bool> doneSending(false);

// ICMP checksum
static unsigned short checksum(void *b, int len) {
    unsigned short *buf = (unsigned short*)b;
    unsigned int sum = 0;
    for (sum = 0; len > 1; len -= 2) sum += *buf++;
    if (len == 1) sum += *(unsigned char*)buf;
    sum = (sum >> 16) + (sum & 0xffff);
    sum += (sum >> 16);
    return (unsigned short)(~sum);
}

// Receiver thread: listens for ICMP replies and records responsive hosts
void receiver_thread_func(int recv_sockfd) {
    char buffer[1500];
    struct sockaddr_in src_addr;
    socklen_t addr_len = sizeof(src_addr);
    // Keep receiving until sender is done and queue empty for a short grace period
    while (!doneSending.load()) {
        ssize_t n = recvfrom(recv_sockfd, buffer, sizeof(buffer), 0, (struct sockaddr*)&src_addr, &addr_len);
        if (n <= 0) continue;
        struct ip* ip_hdr = (struct ip*)buffer;
        int ip_hdr_len = ip_hdr->ip_hl << 2;
        if (n < ip_hdr_len + (int)sizeof(struct icmp)) continue;
        struct icmp* icmp_hdr = (struct icmp*)(buffer + ip_hdr_len);
        if (icmp_hdr->icmp_type == ICMP_ECHOREPLY) {
            char ipbuf[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &src_addr.sin_addr, ipbuf, sizeof(ipbuf));
            cout << "Received ICMP echo reply from " << ipbuf << endl;
            // create directory ./hosts/<ip>/ and write target.txt
            filesystem::path dir = filesystem::path("hosts") / ipbuf;
            error_code ec;
            filesystem::create_directories(dir, ec);
            if (ec) {
                cerr << "Failed to create directory " << dir << ": " << ec.message() << endl;
                continue;
            }
            filesystem::path target = dir / "target.txt";
            ofstream ofs(target.string(), ios::out | ios::trunc);
            if (ofs) {
                ofs << ipbuf << "\n";
                ofs.close();
            } else {
                cerr << "Failed to write " << target << endl;
            }
        }
    }

    // Drain any remaining replies for a short time
    auto deadline = chrono::steady_clock::now() + chrono::seconds(2);
    while (chrono::steady_clock::now() < deadline) {
        ssize_t n = recvfrom(recv_sockfd, buffer, sizeof(buffer), 0, (struct sockaddr*)&src_addr, &addr_len);
        if (n <= 0) continue;
        struct ip* ip_hdr = (struct ip*)buffer;
        int ip_hdr_len = ip_hdr->ip_hl << 2;
        if (n < ip_hdr_len + (int)sizeof(struct icmp)) continue;
        struct icmp* icmp_hdr = (struct icmp*)(buffer + ip_hdr_len);
        if (icmp_hdr->icmp_type == ICMP_ECHOREPLY) {
            char ipbuf[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &src_addr.sin_addr, ipbuf, sizeof(ipbuf));
            cout << "(Late) Received ICMP echo reply from " << ipbuf << endl;
            filesystem::path dir = filesystem::path("hosts") / ipbuf;
            error_code ec;
            filesystem::create_directories(dir, ec);
            if (!ec) {
                filesystem::path target = dir / "target.txt";
                ofstream ofs(target.string(), ios::out | ios::trunc);
                if (ofs) ofs << ipbuf << "\n";
            }
        }
    }
}

// Worker: pop IP from queue and send ICMP echo
void worker_func(int send_sockfd) {
    uint32_t ip;
    while (ipQueue.pop(ip)) {
        struct in_addr out_addr;
        out_addr.s_addr = htonl(ip);
        char ipstr[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &out_addr, ipstr, sizeof(ipstr));
        cout << "Sending ICMP to " << ipstr << "\n";

        // build ICMP echo packet (header + small payload)
        struct {
            struct icmp hdr;
            char payload[32];
        } pkt;
        memset(&pkt, 0, sizeof(pkt));
        pkt.hdr.icmp_type = ICMP_ECHO;
        pkt.hdr.icmp_code = 0;
        pkt.hdr.icmp_id = htons((uint16_t)std::hash<std::thread::id>{}(this_thread::get_id()) & 0xffff);
        pkt.hdr.icmp_seq = htons(1);
        strncpy(pkt.payload, "net_sweep", sizeof(pkt.payload)-1);
        pkt.hdr.icmp_cksum = 0;
        pkt.hdr.icmp_cksum = checksum(&pkt, sizeof(pkt));

        struct sockaddr_in dest{};
        dest.sin_family = AF_INET;
        dest.sin_addr = out_addr;

        ssize_t sent = sendto(send_sockfd, &pkt, sizeof(pkt), 0, (struct sockaddr*)&dest, sizeof(dest));
        if (sent < 0) perror("sendto");
        // do not wait synchronously for reply; receiver thread will handle replies
    }
}

int main(int argc, char* argv[]) {
    if (argc != 3) {
        cerr << "Usage: " << argv[0] << " <Network Address> <Subnet Mask>" << endl;
        return 1;
    }

    // Extract command line arguments: network address and subnet mask
    const char* network_address = argv[1];
    const char* subnet_mask = argv[2];
    
    // validate network address and subnet mask
    struct in_addr net_addr, mask_addr;
    if (inet_pton(AF_INET, network_address, &net_addr) != 1) {
        cerr << "Invalid network address format." << endl;
        return 1;
    }


    if (inet_pton(AF_INET, subnet_mask, &mask_addr) != 1) {
        cerr << "Invalid subnet mask format." << endl;
        return 1;
    }

    // Calculate the network and broadcast addresses
    uint32_t net = ntohl(net_addr.s_addr);
    uint32_t mask = ntohl(mask_addr.s_addr);
    uint32_t network = net & mask;
    uint32_t broadcast = network | ~mask;           

    struct in_addr network_in_addr;
    network_in_addr.s_addr = htonl(network);
    struct in_addr broadcast_in_addr;
    broadcast_in_addr.s_addr = htonl(broadcast);

    cout << "Scanning network: " << inet_ntoa(network_in_addr)
              << " to " << inet_ntoa(broadcast_in_addr) << endl;
    
    // Prepare hosts directory root
    error_code ec;
    filesystem::create_directories("hosts", ec);

    // Create a raw socket (requires root)
    int sockfd = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (sockfd < 0) {
        perror("socket");
        return 1;
    }

    // Set a short recv timeout so receiver can check for shutdown periodically
    struct timeval tv{};
    tv.tv_sec = 1;
    tv.tv_usec = 0;
    setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    // Start receiver thread
    thread receiver(receiver_thread_func, sockfd);

    // Start worker threads
    unsigned int nthreads = thread::hardware_concurrency();
    if (nthreads == 0) nthreads = 4;
    vector<thread> workers;
    for (unsigned int i = 0; i < nthreads; ++i) workers.emplace_back(worker_func, sockfd);

    // Enqueue IPs to probe
    for (uint32_t ip = network + 1; ip < broadcast; ++ip) {
        ipQueue.push(ip);
    }
    ipQueue.close();

    // Wait for workers to finish sending
    for (auto &t : workers) t.join();

    // Signal receiver to finish and join
    doneSending.store(true);
    receiver.join();

    close(sockfd);
    return 0;
}
