/* asvJSON++ Converter -- standalone cross-platform HTTP server
   Serves static frontend and handles /api/convert POST.
   No external dependencies -- uses BSD sockets (POSIX/WinSock).
*/

// Include asvJSON before Windows headers to avoid TRUE/FALSE macro conflicts
#include "../asvjson/asvjson.hpp"

/* ---- Platform abstraction ---- */
#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #define NOMINMAX
  // Undef macros that conflict with enum values in tron.hpp/goon.hpp/etc.
  #ifdef TRUE
    #undef TRUE
  #endif
  #ifdef FALSE
    #undef FALSE
  #endif
  #ifdef NUL
    #undef NUL
  #endif
  #include <windows.h>
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #pragma comment(lib, "ws2_32.lib")
  typedef SOCKET socket_t;
  #define SOCK_CLOSE(fd)  closesocket(fd)
  #define SOCK_ERR        SOCKET_ERROR
  #define SOCK_INVALID    INVALID_SOCKET
  #define SOCK_ERRNO      WSAGetLastError()
  #define SOCK_NONBLOCK(fd) \
    { u_long mode = 1; ioctlsocket(fd, FIONBIO, &mode); }
  static bool sockInit() {
    WSADATA wsa; return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
  }
  static void sockCleanup() { WSACleanup(); }
#else
  #include <sys/socket.h>
  #include <sys/select.h>
  #include <netinet/in.h>
  #include <arpa/inet.h>
  #include <unistd.h>
  #include <fcntl.h>
  #include <dirent.h>
  #include <sys/stat.h>
  typedef int socket_t;
  #define SOCK_CLOSE(fd)  ::close(fd)
  #define SOCK_ERR        (-1)
  #define SOCK_INVALID    (-1)
  #define SOCK_ERRNO      errno
  #define SOCK_NONBLOCK(fd) \
    { int fl = fcntl(fd, F_GETFL, 0); fcntl(fd, F_SETFL, fl | O_NONBLOCK); }
  static bool sockInit() { return true; }
  static void sockCleanup() {}
#endif

#include <iostream>
#include <fstream>
#include <cstring>
#include <cstdlib>
#include <cerrno>
#include <sstream>
#include <atomic>
#include <ctime>
#include <chrono>

/* ---- Logging ---- */
struct LogInfo {
  std::string fromFmt;
  std::string toFmt;
  double durationMs = 0;
  bool success = false;
  std::string error;
};
static void logRequest(const std::string& clientIp, const std::string& raw, const LogInfo* info = nullptr) {
#ifdef _WIN32
  ::CreateDirectoryA("logs", NULL);
#else
  ::mkdir("logs", 0755);
#endif
  std::time_t now = std::time(nullptr);
  struct tm t;
#ifdef _WIN32
  localtime_s(&t, &now);
#else
  localtime_r(&now, &t);
#endif
  char fname[64];
  std::strftime(fname, sizeof(fname), "logs/%Y%m%d_%H%M%S", &t);
  static std::atomic<int> seq{0};
  int n = seq++;
  char suffix[16];
  std::snprintf(suffix, sizeof(suffix), "_%04d.log", n % 10000);
  std::string path = std::string(fname) + suffix;
  // Binary mode: the raw request already carries CRLF line endings, and in text
  // mode every '\n' in it was translated again, so each log line ended up as
  // "\r\r\n". That inflated every file (a 900 KB request logged as ~1 MB) and made
  // the logs awkward to parse after the fact.
  std::ofstream log(path.c_str(), std::ios::binary);
  if (log) {
    log << "IP: " << clientIp << "\n";
    if (info && !info->fromFmt.empty()) {
      log << "From: " << info->fromFmt << " -> To: " << info->toFmt << "\n";
      log << "Duration: " << info->durationMs << " ms\n";
      log << "Status: " << (info->success ? "OK" : "ERROR") << "\n";
      if (!info->error.empty()) log << "Error: " << info->error << "\n";
    }
    log << "---\n";
    log << raw;
  }
}

/* ---- Base64 ---- */
static std::string base64Encode(const std::vector<uint8_t>& buf) {
  static const char* b64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  int val = 0, valb = -6;
  for (auto c : buf) {
    val = (val << 8) + c;
    valb += 8;
    while (valb >= 0) { out.push_back(b64[(val >> valb) & 0x3F]); valb -= 6; }
  }
  if (valb > -6) out.push_back(b64[((val << 8) >> (valb + 8)) & 0x3F]);
  while (out.size() % 4) out.push_back('=');
  return out;
}

static std::vector<uint8_t> base64Decode(const std::string& in) {
  static const std::string b64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  int T[256]; std::memset(T, -1, sizeof(T));
  for (int i = 0; i < 64; i++) T[(int)b64[i]] = i;
  std::vector<uint8_t> out;
  int val = 0, valb = -8;
  for (auto c : in) {
    if (T[(int)c] == -1) continue;
    val = (val << 6) + T[(int)c];
    valb += 6;
    if (valb >= 0) { out.push_back(uint8_t((val >> valb) & 0xFF)); valb -= 8; }
  }
  return out;
}

/* ---- Strip binary preamble ---- */
static std::string stripBinaryPreamble(const std::string& s) {
  if (s.find("[Binary data") == 0) {
    auto n = s.find("\n\n");
    if (n != std::string::npos) return s.substr(n + 2);
  }
  return s;
}

/* ---- JSON helpers ---- */
static std::string jsonEscape(const std::string& s) {
  std::string out; out.reserve(s.size() + 8); out += '"';
  for (auto c : s) {
    switch (c) {
      case '"': out += "\\\""; break; case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break; case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break; case '\f': out += "\\f"; break;
      case '\b': out += "\\b"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char buf[8]; std::snprintf(buf, sizeof(buf), "\\u%04x", (unsigned char)c);
          out += buf;
        } else { out += c; }
    }
  }
  out += '"'; return out;
}

static std::string jsonMsg(bool ok, const std::string& data, bool binary, const std::string& err) {
  if (ok) return "{\"success\":true,\"data\":" + jsonEscape(data) + ",\"binary\":" + (binary?"true":"false") + "}";
  return "{\"success\":false,\"error\":" + jsonEscape(err) + "}";
}

/* ---- MIME types ---- */
static std::string mimeType(const std::string& path) {
  auto ext = path.substr(path.rfind('.') + 1);
  if (ext == "html") return "text/html; charset=utf-8";
  if (ext == "css")  return "text/css; charset=utf-8";
  if (ext == "js")   return "application/javascript; charset=utf-8";
  if (ext == "json") return "application/json; charset=utf-8";
  if (ext == "png")  return "image/png";
  if (ext == "svg")  return "image/svg+xml";
  if (ext == "ico")  return "image/x-icon";
  if (ext == "woff2") return "font/woff2";
  if (ext == "woff") return "font/woff";
  return "application/octet-stream";
}

/* ---- URL decode ---- */
static std::string urlDecode(const std::string& s) {
  std::string out;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '%' && i + 2 < s.size()) {
      unsigned int c = 0;
      if (std::sscanf(s.data() + i + 1, "%2x", &c) != 1) { out += '%'; continue; }
      out += char(c); i += 2;
    } else if (s[i] == '+') { out += ' '; }
    else { out += s[i]; }
  }
  return out;
}

/* ---- Path sanitize ---- */
static bool isSafePath(const std::string& path) {
  if (path.empty() || path[0] != '/') return false;
  if (path.find("..") != std::string::npos) return false;
  if (path.find("//") != std::string::npos) return false;
  if (path.find(':') != std::string::npos) return false;
  if (path.find('\\') != std::string::npos) return false;
  if (path.size() > 4096) return false;
  return true;
}

/* ---- Conversion logic (inline from convert.cpp) ---- */
// The result is carried as data, not as a JSON string: handleAPI used to parse the
// finished response back into a DOM just to read the "success" flag, which re-parsed
// the entire converted document (17 ms and a second megabyte for a 900 KB input).
struct ConvertResult {
  bool ok = false;
  std::string data;
  bool binary = false;
  std::string error;
  std::string toJson() const {
    if (ok)
      return "{\"success\":true,\"data\":" + jsonEscape(data) +
             ",\"binary\":" + (binary ? "true" : "false") + "}";
    return "{\"success\":false,\"error\":" + jsonEscape(error) + "}";
  }
};

static ConvertResult convOk(std::string data, bool binary) {
  ConvertResult r; r.ok = true; r.data = std::move(data); r.binary = binary; return r;
}
static ConvertResult convErr(const std::string& msg) {
  ConvertResult r; r.ok = false; r.error = msg; return r;
}

static ConvertResult doConvert(const std::string& fromFmt, const std::string& toFmt,
                               const std::string& textData, const std::vector<uint8_t>& binData,
                               bool binaryInput, bool pretty = true)
{
  try {
    asvJSON j;

    if (fromFmt.empty() || fromFmt == "JSON") {
      if (!j.parse(textData)) return convErr(j.getLastError());
    } else {
      // For binary formats with text input, decode base64
      std::vector<uint8_t> resolvedBin = binData;
      if (!binaryInput && (fromFmt == "MessagePack" || fromFmt == "BSON" || fromFmt == "CBOR" || fromFmt == "Protobuf" || fromFmt == "UBJSON")) {
        resolvedBin = base64Decode(stripBinaryPreamble(textData));
      }

      bool ok = false;
      if (fromFmt.empty()) {
        ok = j.fromAny(textData);
      } else if (fromFmt == "JSON5") ok = j.fromJSON5(textData);
      else if (fromFmt == "XML") ok = j.fromXML(textData);
      else if (fromFmt == "YAML") ok = j.fromYAML(textData);
      else if (fromFmt == "CSV") ok = j.fromCSV(textData);
      else if (fromFmt == "TOML") ok = j.fromTOML(textData);
      else if (fromFmt == "INI") ok = j.fromINI(textData);
      else if (fromFmt == "Dotenv") ok = j.fromDotenv(textData);
      else if (fromFmt == "JavaProp") ok = j.fromJavaProp(textData);
      else if (fromFmt == "Plist") ok = j.fromPlist(textData);
      else if (fromFmt == "Bencode") {
        if (binaryInput) {
          std::string_view bv(reinterpret_cast<const char*>(resolvedBin.data()), resolvedBin.size());
          ok = j.fromBencode(bv);
        } else {
          ok = j.fromBencode(textData);
        }
      }
      else if (fromFmt == "ADE") ok = j.fromADE(textData);
      else if (fromFmt == "JSONLines") ok = j.fromJSONLines(textData);
      else if (fromFmt == "Sexpr") ok = j.fromSexpr(textData);
      else if (fromFmt == "RON") ok = j.fromRON(textData);
      else if (fromFmt == "TOON") ok = j.fromTOON(textData);
      else if (fromFmt == "TRON") ok = j.fromTRON(textData);
      else if (fromFmt == "GOON") ok = j.fromGOON(textData);
      else if (fromFmt == "ProtobufText") ok = j.fromProtobufText(textData);
      else if (fromFmt == "SVG") ok = j.fromSVG(textData);
      else if (fromFmt == "MessagePack") ok = j.fromMessagePack(resolvedBin.data(), resolvedBin.size());
      else if (fromFmt == "BSON") ok = j.fromBSON(resolvedBin.data(), resolvedBin.size());
      else if (fromFmt == "CBOR") ok = j.fromCBOR(resolvedBin.data(), resolvedBin.size());
      else if (fromFmt == "Protobuf") ok = j.fromProtobuf(resolvedBin.data(), resolvedBin.size());
      else if (fromFmt == "UBJSON") ok = j.fromUBJSON(resolvedBin.data(), resolvedBin.size());
      else if (fromFmt == "CPP" || fromFmt == "CPP_C") ok = j.fromCpp(textData);
      else return convErr("Unknown input format: " + fromFmt);
      if (!ok) return convErr(j.getLastError());
    }

    bool outBinary = (toFmt == "MessagePack" || toFmt == "BSON" || toFmt == "CBOR" || toFmt == "Protobuf" || toFmt == "UBJSON");

    if (outBinary) {
      std::vector<uint8_t> binOut;
      if (toFmt == "MessagePack") binOut = j.toMessagePack();
      else if (toFmt == "CBOR") binOut = j.toCBOR();
      else if (toFmt == "BSON") binOut = j.toBSON();
      else if (toFmt == "Protobuf") binOut = j.toProtobuf();
      else if (toFmt == "UBJSON") binOut = j.toUBJSON();

      return convOk(base64Encode(binOut), true);
    }

    std::string result;
    if (toFmt.empty() || toFmt == "JSON") result = pretty ? j.serialize(true) : j.serialize();
    else if (toFmt == "JSON5") result = pretty ? j.toJSON5(true) : j.toJSON5(false);
    else if (toFmt == "XML") result = j.toXML();
    else if (toFmt == "YAML") result = j.toYAML(pretty);
    else if (toFmt == "CSV") result = j.toCSV();
    else if (toFmt == "TOML") result = j.toTOML(pretty);
    else if (toFmt == "INI") result = j.toINI(pretty);
    else if (toFmt == "Dotenv") result = j.toDotenv();
    else if (toFmt == "JavaProp") result = j.toJavaProp();
    else if (toFmt == "Plist") result = j.toPlist();
    else if (toFmt == "Bencode") result = j.toBencode();
    else if (toFmt == "ADE") result = j.toADE();
    else if (toFmt == "JSONLines") result = j.toJSONLines();
    else if (toFmt == "Sexpr") result = j.toSexpr();
    else if (toFmt == "RON") result = j.toRON(pretty);
    else if (toFmt == "TOON") result = j.toTOON();
    else if (toFmt == "TRON") result = j.toTRON();
    else if (toFmt == "GOON") result = j.toGOON();
    else if (toFmt == "ProtobufText") result = j.toProtobufText();
    else if (toFmt == "SVG") result = j.toSVG();
    else if (toFmt == "CPP") result = j.toCpp();
    else if (toFmt == "CPP_C") {
      CppWriteOptions co;
      co.style = CppWriteOptions::Style::C;
      result = j.toCpp(co);
    }
    else return convErr("Unknown output format: " + toFmt);

    return convOk(std::move(result), false);
  }
  catch (const std::exception& e) {
    return convErr(e.what());
  }
}

/* ---- HTTP Server ---- */
class Server {
public:
  Server(int port, const std::string& publicDir)
    : port_(port), publicDir_(publicDir), sock_(SOCK_INVALID) {}

  bool start() {
    if (!sockInit()) { std::cerr << "Failed to init sockets\n"; return false; }

    sock_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (sock_ == SOCK_INVALID) { std::cerr << "socket() failed\n"; return false; }

    int opt = 1;
#ifdef _WIN32
    setsockopt(sock_, SOL_SOCKET, SO_REUSEADDR, (const char*)&opt, sizeof(opt));
#else
    setsockopt(sock_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#endif



    struct sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(static_cast<uint16_t>(port_));

    if (::bind(sock_, (struct sockaddr*)&addr, sizeof(addr)) == SOCK_ERR) {
      std::cerr << "bind() failed on port " << port_ << "\n"; return false;
    }

    if (::listen(sock_, 16) == SOCK_ERR) {
      std::cerr << "listen() failed\n"; return false;
    }

    std::cout << "Listening on http://0.0.0.0:" << port_ << "\n";
    std::cout << "Public dir: " << publicDir_ << "\n";
    return true;
  }

  void run() {
    while (true) {
      struct sockaddr_in client;
      socklen_t clientLen = sizeof(client);
      socket_t clientSock = ::accept(sock_, (struct sockaddr*)&client, &clientLen);
      if (clientSock == SOCK_INVALID) {
        if (SOCK_ERRNO == EINTR) continue;
        std::cerr << "accept() failed\n"; break;
      }
      char ipStr[64];
      std::snprintf(ipStr, sizeof(ipStr), "%s", inet_ntoa(client.sin_addr));
      // Defense in depth: the library API is bool + lastError and handleAPI
      // fences its encoders, but std::string growth here (16 MB bodies) can
      // still throw bad_alloc/length_error. An escaping exception would
      // propagate out of run() and terminate the whole server - one hostile
      // connection killing every later one. Keep the accept loop alive.
      try {
        handleClient(clientSock, ipStr);
      } catch (const std::exception& e) {
        std::cerr << "client handler error: " << e.what() << "\n";
      } catch (...) {
        std::cerr << "client handler error (unknown)\n";
      }
      SOCK_CLOSE(clientSock);
    }
  }

  ~Server() {
    if (sock_ != SOCK_INVALID) SOCK_CLOSE(sock_);
    sockCleanup();
  }

private:
  int port_;
  std::string publicDir_;
  socket_t sock_;

  /* ---- Recv all (blocking with timeout, size limit) ---- */
  struct RecvResult {
    std::string data;
    bool tooLarge = false;  // Content-Length (or the stream) exceeded MAX_BODY
    bool chunked = false;   // Transfer-Encoding: chunked, which we cannot length-check
  };

  // Case-insensitive ASCII prefix compare (HTTP field names are case-insensitive).
  static bool iequals(const char* a, const char* b, size_t n) {
    for (size_t i = 0; i < n; i++) {
      char ca = a[i], cb = b[i];
      if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca + 32);
      if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb + 32);
      if (ca != cb) return false;
    }
    return true;
  }

  // Value of a header field, looked up line by line inside the header block only.
  static bool findHeader(const std::string& headers, const char* name, std::string& value) {
    size_t nlen = std::strlen(name);
    size_t hp = 0;
    while (hp < headers.size()) {
      size_t eol = headers.find("\r\n", hp);
      if (eol == std::string::npos) eol = headers.size();
      size_t colon = headers.find(':', hp);
      if (colon != std::string::npos && colon < eol && colon - hp == nlen &&
          iequals(headers.data() + hp, name, nlen)) {
        size_t vs = colon + 1;
        while (vs < eol && (headers[vs] == ' ' || headers[vs] == '\t')) vs++;
        value = headers.substr(vs, eol - vs);
        return true;
      }
      hp = eol + 2;
    }
    return false;
  }

  RecvResult recvAll(socket_t fd) {
    RecvResult out;
    std::string& buf = out.data;
    char tmp[16384];
    const size_t MAX_BODY = 16 * 1024 * 1024; // 16 MB

    size_t bodyStart = 0;      // index just past the header block, 0 = headers not seen
    size_t scanned = 0;        // how far the header-block search has already looked
    long bodyLen = -1;         // Content-Length, -1 = not known yet
    bool haveHeaders = false;
    std::string headersBlk;    // the header block, kept to rebuild a chunked request
    std::string chunkBody;     // payload decoded from chunk framing
    size_t chunkPos = 0;       // how much of the raw payload has been consumed
    bool chunkDone = false;    // the terminating 0-size chunk was seen

    while (true) {
      int r = ::recv(fd, tmp, sizeof(tmp), 0);
      if (r <= 0) return out;  // peer closed, or the recv timeout/error fired
      buf.append(tmp, static_cast<size_t>(r));
      if (buf.size() > MAX_BODY) { out.tooLarge = true; return out; }

      // Find the end of the header block, searching only the bytes not looked at
      // yet (minus 3 so a match straddling the chunk edge is still found). The old
      // code re-ran find("\r\n\r\n") and find("Content-Length:") from byte 0 on
      // every chunk and re-copied the whole buffer through stoul(buf.substr(...)),
      // so reading a 1 MB body cost ~60 full passes over it - quadratic, and the
      // origin of the "large files are slow" impression.
      if (!haveHeaders) {
        size_t from = scanned > 3 ? scanned - 3 : 0;
        size_t hl = buf.find("\r\n\r\n", from);
        scanned = buf.size();
        if (hl == std::string::npos) continue;
        haveHeaders = true;
        bodyStart = hl + 4;
        chunkPos = bodyStart;   // chunk framing starts at the payload, not at the request line

        // Looked up in the HEADER BLOCK ONLY. Searching the whole buffer picked up
        // the first "content-length:" anywhere in the PAYLOAD, so a document that
        // happens to contain that word (an HTTP dump) set a bogus length and the
        // real body was cut short.
        std::string headers = buf.substr(0, hl);
        headersBlk = headers;
        std::string cl;
        if (findHeader(headers, "Content-Length", cl)) {
          errno = 0;
          char* end = nullptr;
          unsigned long v = std::strtoul(cl.c_str(), &end, 10);
          if (end != cl.c_str() && errno == ERANGE) { out.tooLarge = true; return out; }
          if (end == cl.c_str()) bodyLen = -1;
          else if (v > MAX_BODY) { out.tooLarge = true; return out; }
          else bodyLen = static_cast<long>(v);
        } else {
          std::string te;
          if (findHeader(headers, "Transfer-Encoding", te) &&
              te.find("chunked") != std::string::npos) {
            // Chunked framing is decoded below. The old code returned the raw,
            // still-framed bytes immediately, so every chunked request (curl -T,
            // fetch() with a stream body) failed with a bogus "Invalid JSON".
            out.chunked = true;
            bodyLen = -1;
          }
        }
      }

      if (out.chunked) {
        // Consume as much "<hex-size>\r\n<payload>\r\n" framing as the buffer holds.
        while (chunkPos < buf.size()) {
          size_t eol = buf.find("\r\n", chunkPos);
          if (eol == std::string::npos) break;                       // size line incomplete
          std::string sz = buf.substr(chunkPos, eol - chunkPos);
          size_t semi = sz.find(';');                                // drop chunk extensions
          if (semi != std::string::npos) sz.erase(semi);
          errno = 0;
          char* end = nullptr;
          unsigned long n = std::strtoul(sz.c_str(), &end, 16);
          if (end == sz.c_str() || errno == ERANGE) { out.tooLarge = true; return out; }
          if (n == 0) { chunkDone = true; break; }                   // last chunk
          if (n > MAX_BODY || chunkBody.size() + n > MAX_BODY) { out.tooLarge = true; return out; }
          size_t dataStart = eol + 2;
          if (dataStart + n + 2 > buf.size()) break;                 // payload not complete yet
          chunkBody.append(buf, dataStart, n);
          chunkPos = dataStart + n + 2;                              // skip the trailing CRLF
        }
        if (chunkDone) {
          out.data = headersBlk + "\r\n\r\n" + chunkBody;
          return out;
        }
        continue;
      }

      if (bodyLen >= 0) {
        size_t bodyHave = buf.size() - bodyStart;
        if (bodyHave >= static_cast<size_t>(bodyLen)) return out;  // full body
      }
      // No Content-Length and not chunked: there is nothing to wait for, so a
      // bodyless request is complete as soon as its headers are.
      else if (haveHeaders) {
        return out;
      }
    }
  }

  /* ---- HTTP response ---- */
  void sendResponse(socket_t fd, int status, const std::string& statusText,
                    const std::string& contentType,
                    const std::string& body,
                    const std::string& extraHeaders = "") {
    std::ostringstream resp;
    resp << "HTTP/1.1 " << status << " " << statusText << "\r\n"
         << "Content-Type: " << contentType << "\r\n"
         << "Content-Length: " << body.size() << "\r\n"
         << "Connection: close\r\n"
         << "Access-Control-Allow-Origin: *\r\n"
         << "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
         << "Access-Control-Allow-Headers: Content-Type\r\n"
         << extraHeaders
         << "\r\n"
         << body;
    std::string respStr = resp.str();
    // send() is NOT required to hand over the whole buffer: on a blocking socket
    // with SO_SNDTIMEO it returns early with a partial count when the timeout
    // expires or the receive window closes, which is routine for a megabyte-sized
    // conversion result on a real (non-loopback) link. Ignoring the return value
    // silently truncated the response, and the browser then failed to parse it -
    // the "it just doesn't convert" the users reported. Push until the buffer is
    // drained; a client that stops reading costs us the socket, not a corrupt body.
    size_t sent = 0;
    while (sent < respStr.size()) {
      int n = ::send(fd, respStr.data() + sent, static_cast<int>(respStr.size() - sent), 0);
      if (n <= 0) break;               // timed out or the peer is gone
      sent += static_cast<size_t>(n);
    }
  }

  /* ---- Static file serving ---- */
  void serveFile(socket_t fd, const std::string& path) {
    std::string filePath = publicDir_ + path;
    if (path == "/" || path.empty()) filePath = publicDir_ + "/index.html";

    std::ifstream file(filePath.c_str(), std::ios::binary);
    if (!file) {
      std::string msg = "<h1>404 Not Found</h1>";
      sendResponse(fd, 404, "Not Found", "text/html", msg);
      return;
    }

    std::string content((std::istreambuf_iterator<char>(file)),
                         std::istreambuf_iterator<char>());

    // Cache control for static assets
    std::string cacheHdr;
    auto dot = filePath.rfind('.');
    if (dot != std::string::npos) {
      std::string ext = filePath.substr(dot);
      if (ext == ".png" || ext == ".svg" || ext == ".woff2") {
        cacheHdr = "Cache-Control: public, max-age=86400\r\n";
      } else if (ext == ".html" || ext == ".js" || ext == ".css") {
        cacheHdr = "Cache-Control: no-cache, no-store, must-revalidate\r\n"
                   "Pragma: no-cache\r\n"
                   "Expires: 0\r\n";
      }
    }

    sendResponse(fd, 200, "OK", mimeType(filePath), content, cacheHdr);
  }

  /* ---- API handler ---- */
  void handleAPI(socket_t fd, std::string_view body, const std::string& clientIp, const std::string& raw) {
    asvJSON req;
    if (!req.parse(body)) {
      // "Invalid JSON" threw away the parser's diagnosis, and for a large document
      // that diagnosis is the whole story: the request wraps the pasted document in
      // ONE JSON string, so anything over the library's per-value cap fails here with
      // "String too long" - which reads as nonsense unless you know the oversized
      // thing is the user's own document. Pass the real message through and name the
      // limit it hit.
      std::string why = req.getLastError();
      if (why.compare(0, 15, "String too long") == 0)
        why += " - the pasted document is what is over the limit, not the request";
      LogInfo li;
      li.fromFmt = "?"; li.toFmt = "?"; li.success = false; li.error = why;
      logRequest(clientIp, raw, &li);
      sendResponse(fd, 400, "Bad Request", "application/json; charset=utf-8",
                   jsonMsg(false, "", false, why));
      return;
    }

    std::string fromFmt = req.getString("from");
    std::string toFmt = req.getString("to");
    bool binaryInput = req.getBool("binary");
    bool pretty = req.optBool("pretty", true);
    std::string textData;
    std::vector<uint8_t> binData;

    if (binaryInput) {
      std::string b64 = stripBinaryPreamble(req.getString("data"));
      binData = base64Decode(b64);
    } else {
      textData = req.getString("data");
    }

    auto t0 = std::chrono::steady_clock::now();
    ConvertResult res = doConvert(fromFmt, toFmt, textData, binData, binaryInput, pretty);
    auto t1 = std::chrono::steady_clock::now();
    double durationMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

    LogInfo li;
    li.fromFmt = fromFmt;
    li.toFmt = toFmt;
    li.durationMs = durationMs;
    li.success = res.ok;
    li.error = res.error;
    logRequest(clientIp, raw, &li);

    sendResponse(fd, 200, "OK", "application/json; charset=utf-8", res.toJson());
  }

  /* ---- Request dispatch ---- */
  void handleClient(socket_t fd, const std::string& clientIp) {
    // Set receive timeout
#ifdef _WIN32
    DWORD rcvto = 10000;
    DWORD sndto = 10000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rcvto, sizeof(rcvto));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char*)&sndto, sizeof(sndto));
#else
    struct timeval tv = {10, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
    RecvResult rr = recvAll(fd);
    if (rr.data.empty()) return;

    // A body over the limit was cut short by recvAll. Feeding the truncated bytes to
    // the parser produced a confusing "Invalid JSON" for what is really a size
    // problem, so say what it is.
    if (rr.tooLarge) {
      LogInfo li;
      li.fromFmt = "?"; li.toFmt = "?"; li.success = false; li.error = "Request body too large";
      logRequest(clientIp, rr.data, &li);
      sendResponse(fd, 413, "Payload Too Large", "application/json",
                   jsonMsg(false, "", false, "Request body too large (limit 16 MB)"));
      return;
    }
    std::string raw = std::move(rr.data);

    // Parse request line
    auto firstLine = raw.substr(0, raw.find("\r\n"));
    auto methodEnd = firstLine.find(' ');
    if (methodEnd == std::string::npos) return;
    std::string method = firstLine.substr(0, methodEnd);

    auto pathEnd = firstLine.find(' ', methodEnd + 1);
    if (pathEnd == std::string::npos) return;
    std::string path = urlDecode(firstLine.substr(methodEnd + 1, pathEnd - methodEnd - 1));
    auto qpos = path.find('?');
    if (qpos != std::string::npos) path = path.substr(0, qpos);

    // Extract body (a view: copying a 900 KB payload here just to hand it to
    // handleAPI, which only reads it, doubled the peak memory of every request)
    auto hdrEnd = raw.find("\r\n\r\n");
    std::string_view body;
    if (hdrEnd != std::string::npos)
      body = std::string_view(raw).substr(hdrEnd + 4);

    // CORS preflight
    if (method == "OPTIONS") {
      sendResponse(fd, 204, "No Content", "", "");
      return;
    }

    // POST /api/convert logs itself, with the conversion outcome attached; logging
    // it here as well wrote the whole request to disk a second time (a 900 KB
    // conversion cost ~1.9 MB of log I/O, synchronously, on the serving thread).
    if (method == "POST" && path == "/api/convert") {
      handleAPI(fd, body, clientIp, raw);
      return;
    }

    // Log all requests
    logRequest(clientIp, raw);

    if (method == "GET") {
      if (!isSafePath(path)) {
        sendResponse(fd, 403, "Forbidden", "text/html", "<h1>403 Forbidden</h1>");
        return;
      }
      serveFile(fd, path);
    }
    else {
      sendResponse(fd, 405, "Method Not Allowed", "text/html", "<h1>405 Method Not Allowed</h1>");
    }
  }
};

int main(int argc, char* argv[]) {
  int port = 3001;
  if (argc >= 2) port = std::atoi(argv[1]);
  if (port <= 0 || port > 65535) port = 3001;

  // Determine public directory: look for ./public/ relative to executable
  std::string exeDir;
  if (argc >= 3) {
    exeDir = argv[2];
  } else {
#ifdef _WIN32
    char buf[MAX_PATH];
    GetModuleFileNameA(NULL, buf, sizeof(buf));
    exeDir = buf;
    auto pos = exeDir.rfind('\\');
    if (pos != std::string::npos) exeDir = exeDir.substr(0, pos);
#else
    exeDir = ".";
#endif
  }
  std::string publicDir = exeDir + "/public";

  Server srv(port, publicDir);
  if (!srv.start()) return 1;
  srv.run();
  return 0;
}
