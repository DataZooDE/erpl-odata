#pragma once

// One login keeps one session of an SAP system. SAP opens a session for every request that has a login and no session cookie; each
// lives for 30 minutes, and the number per user is limited (100 on the A4H trial): a table read in many pages would use them all up.

#include "datazoo/http/request.hpp"
#include "duckdb/common/string_util.hpp"

#include <map>
#include <mutex>
#include <string>

namespace erpl_odata
{

class SapSessions
{
public:
    // Whose session `request` may use; empty: none is kept for it. `login` is a hash of its login, empty without one. SAP fixes the
    // client and the language when a session begins, so another language is another session.
    static std::string KeyOf(const datazoo::http::Request &request, const std::string &login)
    {
        if (login.empty()) {
            return login;
        }
        auto key = request.origin.Base() + "\n" + login;
        for (const auto &header : request.headers) {
            const auto name = duckdb::StringUtil::Lower(header.first);
            if (name == "cookie") {
                return std::string(); // the caller looks after the cookies
            }
            if (name == "accept-language") {
                key += "\n" + name + "=" + header.second;
            }
        }
        const auto question = request.target.find('?');
        if (question != std::string::npos) {
            for (const auto &pair : duckdb::StringUtil::Split(request.target.substr(question + 1), '&')) {
                const auto name = duckdb::StringUtil::Lower(pair.substr(0, pair.find('=')));
                if (name == "sap-client" || name == "sap-language") {
                    key += "\n" + name + pair.substr(name.size());
                }
            }
        }
        return key;
    }

    // Adds the cookie of the session, if there is one.
    void AddTo(datazoo::http::Request &request, const std::string &key)
    {
        std::lock_guard<std::mutex> guard(lock);
        const auto found = sessions.find(key);
        if (found != sessions.end()) {
            request.headers.emplace_back("Cookie", found->second);
        }
    }

    // Notes the session that an answer opens or ends. A refused login ends it, too.
    void Learn(const datazoo::http::Response &response, const std::string &key)
    {
        if (key.empty()) {
            return;
        }
        std::lock_guard<std::mutex> guard(lock);
        if (response.status == 401) {
            sessions.erase(key);
            return;
        }
        for (const auto &header : response.headers) {
            if (header.first != "set-cookie" || !duckdb::StringUtil::StartsWith(header.second, "SAP_SESSIONID_")) {
                continue;
            }
            const auto end = header.second.find(';');
            const auto cookie = header.second.substr(0, end);
            const auto attributes = duckdb::StringUtil::Lower(end == std::string::npos ? std::string() : header.second.substr(end));
            const auto equals = cookie.find('=');
            const bool ended = equals == std::string::npos || equals + 1 == cookie.size() || attributes.find("max-age=0") != std::string::npos ||
                               attributes.find("01-jan-1970") != std::string::npos || attributes.find("01 jan 1970") != std::string::npos;
            if (ended || cookie.size() > MAX_COOKIE || cookie.find_first_of(" \t,\"") != std::string::npos) {
                sessions.erase(key);
                continue;
            }
            if (sessions.size() >= MAX_SESSIONS && !sessions.count(key)) {
                sessions.erase(sessions.begin()); // costs that login a new session
            }
            sessions[key] = cookie;
        }
    }

private:
    static constexpr size_t MAX_SESSIONS = 256;
    static constexpr size_t MAX_COOKIE = 4096;

    std::mutex lock;
    std::map<std::string, std::string> sessions;
};

} // namespace erpl_odata
