// SPDX-License-Identifier: GPL-3.0-or-later
#include "client/native_connection.h"

namespace urdpc {

NativeConnection::NativeConnection(ClientConfig cfg, ClientEvents* events)
    : client_(std::move(cfg), events)
{
}

void NativeConnection::stop()
{
    stop_ = true;
    sock_.cancel();
    wake_.signal();
}

void NativeConnection::post(std::function<void(RdpClient&)> fn)
{
    {
        std::lock_guard lk(mx_);
        if (over_)
            return;
        tasks_.push_back(std::move(fn));
    }
    wake_.signal();
}

bool NativeConnection::flush()
{
    if (!client_.has_output())
        return true;
    const Bytes out = client_.take_output();
    return tls_on_ ? tls_.write_all(out.data(), out.size()) : sock_.send_all(out.data(), out.size());
}

std::string NativeConnection::lost(const char* what)
{
    end_ = sock_.network_lost() ? ConnectionEnd::NetworkLost : ConnectionEnd::PeerClosed;
    return sock_.last_error().empty() ? what : std::string(what) + ": " + sock_.last_error();
}

bool NativeConnection::run(const std::string& host, uint16_t port, std::string* err)
{
    // stopped in the middle of anything: the end asked for, no failure
    const bool ok = run_until_end(host, port, err) || stop_;
    if (ok)
        end_ = ConnectionEnd::Finished;
    std::lock_guard lk(mx_);
    over_ = true;
    tasks_.clear();
    return ok;
}

bool NativeConnection::run_until_end(const std::string& host, uint16_t port, std::string* err)
{
    if (!sock_.connect(host, port, err)) {
        end_ = ConnectionEnd::NoConnection;
        return false;
    }
    client_.start();
    if (!flush()) {
        *err = lost("sending failed");
        return false;
    }
    std::vector<uint8_t> buf(256 * 1024);
    while (!stop_) {
        if (client_.wants_tls()) {
            if (!tls_.handshake(&sock_, host, err)) {
                const std::string why = lost("connection lost");
                if (!sock_.last_error().empty())
                    *err += " (" + why + ")";
                return false;
            }
            if (verify_cert_ && !verify_cert_(tls_.cert_sha256(), err))
                return false;
            tls_on_ = true;
            client_.tls_established(tls_.public_key(), tls_.cert_sha256());
            if (!flush()) {
                *err = lost("sending failed");
                return false;
            }
            continue;
        }
        int ready = 1;
        if (!(tls_on_ && tls_.pending() > 0)) {
            ready = wait_readable(sock_.fd(), wake_.fd(), 1000);
            if (ready < 0) {
                *err = "poll failed";
                return false;
            }
        }
        if (ready & 2) {
            wake_.drain();
            std::vector<std::function<void(RdpClient&)>> tasks;
            {
                std::lock_guard lk(mx_);
                tasks.swap(tasks_);
            }
            for (auto& t : tasks)
                t(client_);
        }
        if (ready & 1) {
            const long n = tls_on_ ? tls_.read_some(buf.data(), buf.size())
                                   : sock_.recv_some(buf.data(), buf.size());
            if (n <= 0) {
                if (client_.state() == RdpClient::State::Closed)
                    return true;
                *err = lost("receiving failed");
                if (n == 0)
                    *err = "connection closed by server";
                if (!client_.error().empty())
                    *err += ": " + client_.error();
                return false;
            }
            if (!client_.receive(ByteView(buf.data(), static_cast<size_t>(n)))) {
                flush();
                if (client_.state() == RdpClient::State::Closed)
                    return true;
                *err = client_.error();
                return false;
            }
        }
        if (!flush()) {
            *err = lost("sending failed");
            return false;
        }
    }
    return true;
}

}  // namespace urdpc
