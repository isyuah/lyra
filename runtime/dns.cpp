#include "managed.h"
#include "net.h"
#include "strings.h"

#include <ares.h>
#include <climits>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct Record {
    std::string owner;
    ares_dns_rec_type_t kind;
    unsigned ttl;
    std::string value;
    uint16_t priority{}, weight{}, port{};
    std::vector<std::string> text;
};

struct Reply {
    ares_status_t status{ARES_ENODATA};
    std::vector<Record> records;
};

struct ResolverLibrary {
    int status;
#ifdef _WIN32
    bool winsock{};
#endif

    ResolverLibrary() {
        std::lock_guard lock(lyraRuntime::net::libraryInitializationMutex());
#ifdef _WIN32
        WSADATA data;
        winsock = WSAStartup(MAKEWORD(2, 2), &data) == 0;
        if (!winsock) { status = ARES_ENOTINITIALIZED; return; }
#endif
        status = ares_library_init(ARES_LIB_INIT_ALL);
    }

    ~ResolverLibrary() {
        std::lock_guard lock(lyraRuntime::net::libraryInitializationMutex());
        if (status == ARES_SUCCESS) ares_library_cleanup();
#ifdef _WIN32
        if (winsock) WSACleanup();
#endif
    }
};

std::string_view view(const void* value) { return {lyraStringBytes(value), lyraStringLength(value)}; }

const void* copy(std::string_view value) { return lyraStringFromBytes(value.data(), value.size()); }

bool readValue(Record& record, const ares_dns_rr_t* rr) {
    auto string = [&](ares_dns_rr_key_t key) {
        auto* value = ares_dns_rr_get_str(rr, key);
        if (!value || !lyraUtf8Valid(value, std::strlen(value))) return false;
        record.value = value;
        return true;
    };
    switch (record.kind) {
        case ARES_REC_TYPE_A: {
            auto* ip = ares_dns_rr_get_addr(rr, ARES_RR_A_ADDR);
            if (!ip) return false;
            record.value.assign(reinterpret_cast<const char*>(ip), 4);
            return true;
        }
        case ARES_REC_TYPE_AAAA: {
            auto* ip = ares_dns_rr_get_addr6(rr, ARES_RR_AAAA_ADDR);
            if (!ip) return false;
            record.value.assign(reinterpret_cast<const char*>(ip), 16);
            return true;
        }
        case ARES_REC_TYPE_CNAME: return string(ARES_RR_CNAME_CNAME);
        case ARES_REC_TYPE_NS: return string(ARES_RR_NS_NSDNAME);
        case ARES_REC_TYPE_PTR: return string(ARES_RR_PTR_DNAME);
        case ARES_REC_TYPE_MX:
            record.priority = ares_dns_rr_get_u16(rr, ARES_RR_MX_PREFERENCE);
            return string(ARES_RR_MX_EXCHANGE);
        case ARES_REC_TYPE_SRV:
            record.priority = ares_dns_rr_get_u16(rr, ARES_RR_SRV_PRIORITY);
            record.weight = ares_dns_rr_get_u16(rr, ARES_RR_SRV_WEIGHT);
            record.port = ares_dns_rr_get_u16(rr, ARES_RR_SRV_PORT);
            return string(ARES_RR_SRV_TARGET);
        case ARES_REC_TYPE_TXT: {
            const auto count = ares_dns_rr_get_abin_cnt(rr, ARES_RR_TXT_DATA);
            for (std::size_t index = 0; index < count; ++index) {
                std::size_t size = 0;
                auto* bytes = ares_dns_rr_get_abin(rr, ARES_RR_TXT_DATA, index, &size);
                if (!bytes) return false;
                record.text.emplace_back(reinterpret_cast<const char*>(bytes), size);
            }
            return true;
        }
        default: return false;
    }
}

bool supported(ares_dns_rec_type_t kind) {
    switch (kind) {
        case ARES_REC_TYPE_A: case ARES_REC_TYPE_AAAA: case ARES_REC_TYPE_CNAME: case ARES_REC_TYPE_NS:
        case ARES_REC_TYPE_PTR: case ARES_REC_TYPE_MX: case ARES_REC_TYPE_SRV: case ARES_REC_TYPE_TXT: return true;
        default: return false;
    }
}

void receive(void* data, ares_status_t status, std::size_t, const ares_dns_record_t* response) {
    auto& reply = *static_cast<Reply*>(data);
    reply.status = status;
    if (status != ARES_SUCCESS) return;
    const auto count = ares_dns_record_rr_cnt(response, ARES_SECTION_ANSWER);
    for (std::size_t index = 0; index < count; ++index) {
        const auto* rr = ares_dns_record_rr_get_const(response, ARES_SECTION_ANSWER, index);
        const auto type = ares_dns_rr_get_type(rr);
        if (!supported(type) || ares_dns_rr_get_class(rr) != ARES_CLASS_IN) continue;
        const auto* owner = ares_dns_rr_get_name(rr);
        if (!owner || !lyraUtf8Valid(owner, std::strlen(owner))) { reply.status = ARES_EBADRESP; return; }
        Record record{owner, type, ares_dns_rr_get_ttl(rr)};
        if (!readValue(record, rr)) { reply.status = ARES_EBADRESP; return; }
        reply.records.push_back(std::move(record));
    }
}

void lookup(Reply& reply, const std::string& name, ares_dns_rec_type_t type, const std::string& server, int timeoutMs) {
    static const ResolverLibrary library;
    if (library.status != ARES_SUCCESS) { reply.status = static_cast<ares_status_t>(library.status); return; }
    ares_options options{};
    options.evsys = ARES_EVSYS_DEFAULT;
    options.timeout = timeoutMs;
    ares_channel_t* raw{};
    {
        std::lock_guard lock(lyraRuntime::net::libraryInitializationMutex());
        reply.status = static_cast<ares_status_t>(ares_init_options(&raw, &options, ARES_OPT_EVENT_THREAD | ARES_OPT_TIMEOUTMS));
    }
    if (reply.status != ARES_SUCCESS) return;
    auto channel = std::unique_ptr<ares_channel_t, decltype(&ares_destroy)>(raw, ares_destroy);
    if (!server.empty()) {
        reply.status = static_cast<ares_status_t>(ares_set_servers_ports_csv(raw, server.c_str()));
        if (reply.status != ARES_SUCCESS) return;
    }
    const auto queued = ares_query_dnsrec(raw, name.c_str(), ARES_CLASS_IN, type, receive, &reply, nullptr);
    const auto wait = queued == ARES_SUCCESS ? ares_queue_wait_empty(raw, timeoutMs) : queued;
    if (wait != ARES_SUCCESS) {
        channel.reset();
        reply.status = wait;
    }
}

}

extern "C" Reply* lyraDnsQuery(const void* hostname, int64_t queryType, const void* serverAddress, int64_t timeoutMs) {
    auto name = view(hostname), server = view(serverAddress);
    const auto type = static_cast<ares_dns_rec_type_t>(queryType);
    auto* response = ::new (lyraGcAllocAtomic(sizeof(Reply))) Reply{};
    lyraRuntime::GcNativeRoots keep(response);
    lyraGcFinalizeUnordered(response, [](void* data, void*) { static_cast<Reply*>(data)->~Reply(); });
    if (name.empty() || name.size() > 254 || name.find('\0') != name.npos || !supported(type) || timeoutMs < 1 || timeoutMs > INT_MAX) {
        response->status = ARES_EBADNAME;
        return response;
    }
    const std::string request(name), resolver(server);
    {
        lyraRuntime::GcBlocking blocked;
        lookup(*response, request, type, resolver, static_cast<int>(timeoutMs));
    }
    return response;
}

extern "C" int64_t lyraDnsStatus(const Reply* reply) { return reply->status; }
extern "C" int64_t lyraDnsErrorKind(int64_t status) {
    switch (status) {
        case ARES_ENOTFOUND: return 1;
        case ARES_ENODATA: return 2;
        case ARES_ETIMEOUT: return 3;
        case ARES_EREFUSED: return 4;
        case ARES_EBADNAME: case ARES_EBADSTR: return 5;
        default: return 0;
    }
}
extern "C" const void* lyraDnsErrorText(int64_t status) { return copy(ares_strerror(static_cast<int>(status))); }
extern "C" int64_t lyraDnsCount(const Reply* reply) { return reply->records.size(); }
extern "C" const void* lyraDnsOwner(const Reply* reply, int64_t index) { return copy(reply->records[index].owner); }
extern "C" int64_t lyraDnsTtl(const Reply* reply, int64_t index) { return reply->records[index].ttl; }
extern "C" int64_t lyraDnsKind(const Reply* reply, int64_t index) { return reply->records[index].kind; }
extern "C" const void* lyraDnsValue(const Reply* reply, int64_t index) { return copy(reply->records[index].value); }
extern "C" int64_t lyraDnsPriority(const Reply* reply, int64_t index) { return reply->records[index].priority; }
extern "C" int64_t lyraDnsWeight(const Reply* reply, int64_t index) { return reply->records[index].weight; }
extern "C" int64_t lyraDnsPort(const Reply* reply, int64_t index) { return reply->records[index].port; }
extern "C" int64_t lyraDnsTextCount(const Reply* reply, int64_t index) { return reply->records[index].text.size(); }
extern "C" const void* lyraDnsText(const Reply* reply, int64_t index, int64_t segment) { return copy(reply->records[index].text[segment]); }
