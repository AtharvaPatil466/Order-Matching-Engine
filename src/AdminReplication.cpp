// AdminReplication — the admin port of a node that replicates: GET
// /replication, its gauges, and POST /promote (AdminServer::setReplication).

#include "AdminServer.h"
#include "AuditLog.h"    // auditWallNs
#include "ConfigHash.h"  // hex64

#include <chrono>
#include <cstdio>
#include <fcntl.h>
#include <iostream>
#include <sstream>
#include <unistd.h>

namespace OrderMatcher {

namespace {

// A peer names itself and a refusal quotes it, so both are escaped.
std::string quoted(const std::string& s) {
    std::string out = "\"";
    for (const char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (static_cast<unsigned char>(c) < 0x20) {
            char b[8];
            std::snprintf(b, sizeof b, "\\u%04x", c);
            out += b;
        } else {
            out += c;
        }
    }
    return out + "\"";
}

// A node of a quorum has names of its own. A witness that was elected ships and
// commits like a primary and serves no client, so it is never called one.
const char* roleName(const ReplicationStatus& s, bool quorum) {
    const bool primary = s.role == ReplicationStatus::Role::Primary;
    if (!quorum) return primary ? "primary" : "standby";
    // It has the newer term already, and exits once that is on its disk.
    if (s.higherTermSeen) return "deposed";
    if (s.journalOnly) return primary ? "leading-witness" : "witness";
    return primary ? "primary" : "replica";
}

}  // namespace

void AdminServer::setReplication(ReplicationControl control) {
    replication_ = std::move(control);
    const auto gauge = [this](const char* name, auto read) {
        addMetric(name, [this, read] { return static_cast<uint64_t>(read(replication_.status())); });
    };
    gauge("replicationRole", [](const ReplicationStatus& s) {   // 1 primary, 2 standby, 3 leading witness
        return s.role != ReplicationStatus::Role::Primary ? 2 : s.journalOnly ? 3 : 1;
    });
    gauge("replicationConnected", [](const ReplicationStatus& s) { return s.connected; });
    gauge("replicationLagRecords", [](const ReplicationStatus& s) { return s.lagRecords; });
    gauge("replicationLagBytes", [](const ReplicationStatus& s) { return s.lagBytes; });
    // Counted from this start while there has been no ack, so an alert on the
    // age also fires for a standby that never came.
    const auto began = std::chrono::steady_clock::now();
    gauge("replicationLastAckAgeSeconds", [began](const ReplicationStatus& s) {
        return s.secondsSinceAck >= 0
                   ? s.secondsSinceAck
                   : std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    });
    gauge("replicationHigherTermSeen", [](const ReplicationStatus& s) { return s.higherTermSeen; });
}

std::string AdminServer::generateReplicationResponse() const {
    if (!replication_.status) return "{\"role\":\"none\"}";
    const ReplicationStatus s = replication_.status();
    const ReplicationIdentity self = replication_.identity();
    std::ostringstream o;
    o << "{\"role\":\"" << roleName(s, replication_.quorum) << "\",\"clusterId\":" << quoted(self.clusterId)
      << ",\"nodeId\":" << quoted(self.nodeId) << ",\"configHash\":\"" << hex64(self.configHash)
      << "\",\"term\":" << s.term << ",\"connected\":" << (s.connected ? "true" : "false")
      << ",\"peer\":" << quoted(s.peer) << ",\"shippedIndex\":" << s.shippedIndex
      << ",\"ackedIndex\":" << s.ackedIndex << ",\"lagRecords\":" << s.lagRecords
      << ",\"lagBytes\":" << s.lagBytes << ",\"secondsSinceAck\":";
    if (s.secondsSinceAck < 0) o << "null";
    else o << s.secondsSinceAck;
    o << ",\"higherTermSeen\":" << (s.higherTermSeen ? "true" : "false")
      << ",\"lastRefusal\":" << quoted(s.lastRefusal);
    if (s.blank) o << ",\"diskWasEmpty\":true";
    if (replication_.quorum) {
        o << ",\"durableIndex\":" << s.durableIndex << ",\"committedIndex\":" << s.committedIndex
          << ",\"peers\":[";
        for (size_t i = 0; i < s.peers.size(); ++i)
            o << (i ? "," : "") << "{\"nodeId\":" << quoted(s.peers[i].nodeId)
              << ",\"connected\":" << (s.peers[i].connected ? "true" : "false")
              << ",\"ackedIndex\":" << s.peers[i].ackedIndex << "}";
        o << "]";
    }
    o << "}";
    return o.str();
}

bool AdminServer::auditPromotion(const char* event, const std::string& from,
                                 const std::string& detail) const {
    const ReplicationIdentity self = replication_.identity();
    const std::string line = "{\"timeNs\":" + std::to_string(auditWallNs()) + ",\"event\":\"" + event +
                             "\",\"cluster\":" + quoted(self.clusterId) + ",\"node\":" +
                             quoted(self.nodeId) + ",\"from\":" + quoted(from) + ",\"detail\":" +
                             quoted(detail) + "}\n";
    std::cerr << "[Promote] " << line << std::flush;
    const int fd = ::open(replication_.auditPath.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    const bool written =
        ::write(fd, line.data(), line.size()) == static_cast<ssize_t>(line.size()) && ::fsync(fd) == 0;
    ::close(fd);
    return written;
}

std::string AdminServer::handlePromote(const std::string& body, const std::string& from) {
    const auto refuse = [](const char* status, const std::string& why) {
        return httpResponse(status, "{\"promoted\":false,\"error\":" + quoted(why) + "}");
    };
    // --admin-no-auth opens the read-only views to whoever reaches the port.
    // It must not also let them start a second primary.
    if (adminToken_.empty())
        return refuse("403 Forbidden", "promotion needs an admin token, and this port runs without one");
    if (!replication_.status)
        return refuse("409 Conflict", "this node replicates nothing: it is not a standby");

    const auto audited = [&](const char* status, const std::string& why) {
        auditPromotion("promote_refused", from, why);
        return refuse(status, why);
    };
    const size_t end = body.find_last_not_of(" \t\r\n");
    if (!replication_.quorum && body.substr(0, end == std::string::npos ? 0 : end + 1) != kPromoteConfirmation)
        return audited("400 Bad Request",
                       std::string("kill or power off the old primary first, then send the body: ") +
                           kPromoteConfirmation);
    const ReplicationStatus s = replication_.status();
    if (s.role != ReplicationStatus::Role::Standby || !replication_.promote)
        return audited("409 Conflict", s.journalOnly ? "this witness leads already: promote an engine now"
                                                     : "this node is not a standby");
    // The confirmation is about a process this node is still hearing from.
    if (!replication_.quorum && s.connected)
        return audited("409 Conflict", "the old primary is alive: " +
                                           (s.peer.empty() ? "it" : s.peer) +
                                           " is still connected to this standby. Kill it or power it "
                                           "off, then ask again");
    // The term file is in the same directory: if this cannot be written, a
    // promotion could not have been made durable either.
    if (!auditPromotion("promote_requested", from,
                        "last record " + std::to_string(replication_.quorum ? s.durableIndex : s.ackedIndex) + " of term " +
                            std::to_string(s.term) + ", old primary " + s.peer +
                            "; known lag " + std::to_string(s.lagRecords) + " records"))
        return refuse("500 Internal Server Error",
                      "cannot write the audit file " + replication_.auditPath + "; not promoted");
    uint64_t term = 0;
    std::string err;
    if (!replication_.promote(term, err)) {
        auditPromotion("promote_failed", from, err);
        return refuse("500 Internal Server Error", err);
    }
    auditPromotion(s.journalOnly ? "witness_leads" : "promoted", from, "term " + std::to_string(term));
    return httpResponse("200 OK", "{\"promoted\":true,\"term\":" + std::to_string(term) +
                                      (s.journalOnly ? ",\"trading\":false,\"next\":\"nobody trades until an "
                                                       "engine is promoted: ask one once its durableIndex is "
                                                       "this node's\"}"
                                                     : "}"));
}

}  // namespace OrderMatcher
