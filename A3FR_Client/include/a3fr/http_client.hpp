#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace a3fr::http {

struct Response {
    bool                 ok          = false;
    int                  statusCode  = 0;
    std::string          contentType;
    std::vector<uint8_t> body;
    std::string          errorCode;
};

// Performs a strict HTTPS GET (no redirects, TLS required, bounded response size).
Response GetHttps(const std::wstring& host, const std::wstring& path, std::size_t maxBytes);

} // namespace a3fr::http
