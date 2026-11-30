#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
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

// Performs a strict HTTPS multipart/form-data POST (no redirects, TLS required).
Response PostHttpsMultipart(
    const std::wstring& host,
    const std::wstring& path,
    const std::vector<std::pair<std::string, std::string>>& fields,
    const std::string& fileFieldName,
    const std::string& fileName,
    const std::string& fileMime,
    const std::vector<uint8_t>& fileBytes,
    std::size_t maxRespBytes);

} // namespace a3fr::http
