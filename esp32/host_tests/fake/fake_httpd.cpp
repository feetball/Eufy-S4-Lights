#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>

#include "esp_http_server.h"

namespace {
std::mutex serverTask;  // held for anything the real server task would run
std::map<int, esp_err_t (*)(httpd_req_t*)> handlers;
httpd_open_func_t openFn = nullptr;
std::mutex repliesMutex;
std::condition_variable repliesChanged;
std::map<int, std::string> replies;
int handle = 1;

bool complete(const std::string& raw) {
  const size_t end = raw.find("\r\n\r\n");
  if (end == std::string::npos) return false;
  const size_t at = raw.find("Content-Length: ");
  if (at == std::string::npos || at > end) return false;
  return raw.size() >= end + 4 + std::stoul(raw.substr(at + 16));
}
}  // namespace

bool httpd_uri_match_wildcard(const char*, const char*, size_t) { return true; }

esp_err_t httpd_start(httpd_handle_t* h, const httpd_config_t* config) {
  *h = &handle;
  openFn = config->open_fn;
  return ESP_OK;
}

esp_err_t httpd_register_uri_handler(httpd_handle_t, const httpd_uri_t* uri) {
  handlers[uri->method] = uri->handler;
  return ESP_OK;
}

esp_err_t httpd_resp_set_status(httpd_req_t* r, const char* status) {
  r->status = status;
  return ESP_OK;
}

esp_err_t httpd_resp_set_type(httpd_req_t* r, const char* type) {
  r->type = type;
  return ESP_OK;
}

esp_err_t httpd_resp_set_hdr(httpd_req_t* r, const char* field, const char* value) {
  r->headers[field] = value;
  return ESP_OK;
}

esp_err_t httpd_resp_send(httpd_req_t* r, const char* buf, ssize_t length) {
  r->out.assign(buf, length < 0 ? strlen(buf) : static_cast<size_t>(length));
  r->done = true;
  return ESP_OK;
}

esp_err_t httpd_resp_send_chunk(httpd_req_t* r, const char* buf, ssize_t length) {
  if (!buf) {
    r->done = true;
    return ESP_OK;
  }
  r->out.append(buf, length < 0 ? strlen(buf) : static_cast<size_t>(length));
  return ESP_OK;
}

int httpd_req_recv(httpd_req_t* r, char* buf, size_t length) {
  const size_t n = std::min(length, r->in.size() - r->inPos);
  memcpy(buf, r->in.data() + r->inPos, n);
  r->inPos += n;
  return static_cast<int>(n);
}

int httpd_req_to_sockfd(httpd_req_t* r) { return r->fd; }

esp_err_t httpd_queue_work(httpd_handle_t, httpd_work_fn_t work, void* arg) {
  std::lock_guard<std::mutex> lock(serverTask);
  work(arg);
  return ESP_OK;
}

int httpd_socket_send(httpd_handle_t, int fd, const char* buf, size_t length, int) {
  std::lock_guard<std::mutex> lock(repliesMutex);
  replies[fd].append(buf, length);
  repliesChanged.notify_all();
  return static_cast<int>(length);
}

esp_err_t httpd_sess_trigger_close(httpd_handle_t, int) { return ESP_OK; }

namespace fakehttpd {

void open(int fd) {
  std::lock_guard<std::mutex> lock(serverTask);
  {
    std::lock_guard<std::mutex> replyLock(repliesMutex);
    replies.erase(fd);
  }
  if (openFn) openFn(&handle, fd);
}

esp_err_t serve(httpd_req_t* r) {
  std::lock_guard<std::mutex> lock(serverTask);
  r->handle = &handle;
  return handlers.at(r->method)(r);
}

std::string waitReply(int fd) {
  std::unique_lock<std::mutex> lock(repliesMutex);
  repliesChanged.wait_for(lock, std::chrono::seconds(20), [fd] { return complete(replies[fd]); });
  return complete(replies[fd]) ? replies[fd] : std::string();
}

}  // namespace fakehttpd
