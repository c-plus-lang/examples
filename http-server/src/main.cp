#import <std.thread>:(Thread, Mutex)
#import <std.string>:(String, string)
#import <std.net>
#import <std.mem>
#import <std.os>
#import <std.io>
#import <std.http>

/* This example deliberately closes each connection after one request. */
#define MAX_HEADER 16384
#define MAX_CLIENTS 64
#define CLIENT_TIMEOUT 5

struct Client { int fd; };

static Mutex clients_mutex;
static int clients_active;

/* Convert the library's logical index back to a pointer into this mutable buffer. */
static char *find_text(char *text, const char *needle) {
    isize index = string(text):find(string(needle));
    return index < 0 ? 0 : text + index;
}

static int send_all(int fd, const char *data, usize length) {
    while (length) {
        isize sent = net:send_bytes(fd, data, length);
        if (sent < 0 && net:interrupted()) continue;
        if (sent <= 0) return 0;
        data += sent;
        length -= (usize)sent;
    }
    return 1;
}

static void respond(int fd, int code, int head) {
    const char *status;
    const char *body;
    const char *extra = "";
    char header[512];
    int length;
    switch (code) {
    case 200: status = "200 OK"; body = "Hello from C plus!\n"; break;
    case 204: status = "204 No Content"; body = ""; break;
    case 400: status = "400 Bad Request"; body = "Bad Request\n"; break;
    case 404: status = "404 Not Found"; body = "Not Found\n"; break;
    case 405: status = "405 Method Not Allowed"; body = "Method Not Allowed\n"; extra = "Allow: GET, HEAD\r\n"; break;
    case 408: status = "408 Request Timeout"; body = "Request Timeout\n"; break;
    case 413: status = "413 Content Too Large"; body = "Content Too Large\n"; break;
    case 431: status = "431 Request Header Fields Too Large"; body = "Request Header Fields Too Large\n"; break;
    case 505: status = "505 HTTP Version Not Supported"; body = "HTTP Version Not Supported\n"; break;
    default: status = "503 Service Unavailable"; body = "Service Unavailable\n"; break;
    }
    length = http:response_header(header, sizeof(header), status, string(body).length, extra, code == 204);
    if (length < 0 || (usize)length >= sizeof(header)) return;
    if (send_all(fd, header, (usize)length) && !head)
        send_all(fd, body, string(body).length);
}

static void reject_client(int fd) {
    char discard[1024];
    usize drained = 0;
    respond(fd, 503, 0);
    net:shutdown_write(fd);
    /* Never wait for a rejected client in the accept loop. */
    while (drained < 65536) {
        isize count = net:receive_nowait(fd, discard, sizeof(discard));
        if (count < 0 && net:interrupted()) continue;
        if (count <= 0) break;
        drained += (usize)count;
    }
    net:close_socket(fd);
}

static int valid_field_name(const char *name) {
    const char *p = name;
    if (!*p) return 0;
    while (*p) {
        unsigned char ch = (unsigned char)*p++;
        char token[] = { (char)ch, 0 };
        if (!((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= 'a' && ch <= 'z')) && string("!#$%&'*+-.^_`|~"):find(string(token)) < 0) return 0;
    }
    return 1;
}

static int parse_request(char *request, int *head) {
    char *line_end = find_text(request, "\r\n");
    char *method_end, *target, *version, *line;
    int hosts = 0, lengths = 0, count = 0;
    if (!line_end) return 400;
    *line_end = 0;
    method_end = find_text(request, " ");
    if (!method_end || method_end == request) return 400;
    *method_end = 0;
    target = method_end + 1;
    version = find_text(target, " ");
    if (!version || version == target) return 400;
    *version++ = 0;
    if (find_text(version, " ") || target[0] != '/' || find_text(target, "#")) return 400;
    for (line = request; *line; ++line)
        if (!valid_field_name((char[]){ *line, 0 })) return 400;
    for (line = target; *line; ++line)
        if ((unsigned char)*line <= 32 || (unsigned char)*line >= 127) return 400;
    *head = string(request):equals(string("HEAD"));
    if (!string(version):equals(string("HTTP/1.1"))) return 505;
    line = line_end + 2;
    while (*line) {
        char *end = find_text(line, "\r\n");
        char *colon, *value, *p, *value_end;
        if (!end || ++count > 100) return 400;
        if (end == line) break;
        *end = 0;
        colon = find_text(line, ":");
        if (!colon) return 400;
        *colon = 0;
        if (!valid_field_name(line)) return 400;
        value = colon + 1;
        while (*value == ' ' || *value == '\t') ++value;
        value_end = end;
        while (value_end > value && (value_end[-1] == ' ' || value_end[-1] == '\t')) --value_end;
        *value_end = 0;
        for (p = value; *p; ++p)
            if (((unsigned char)*p < 32 && *p != '\t') || (unsigned char)*p == 127) return 400;
        if (string(line):equals_ascii_case(string("Host"))) {
            if (++hosts != 1 || !*value || find_text(value, " ") ||
                find_text(value, "\t") || find_text(value, ",")) return 400;
        } else if (string(line):equals_ascii_case(string("Content-Length"))) {
            int nonzero = 0;
            if (++lengths != 1) return 400;
            if (!*value) return 400;
            for (p = value; *p; ++p) {
                if (*p < '0' || *p > '9') return 400;
                if (*p != '0') nonzero = 1;
            }
            if (nonzero) return 413;
        } else if (string(line):equals_ascii_case(string("Transfer-Encoding"))) {
            return 400;
        }
        line = end + 2;
    }
    if (hosts != 1) return 400;
    if (!string(request):equals(string("GET")) && !*head) return 405;
    if (string(target):equals(string("/"))) return 200;
    if (string(target):equals(string("/health"))) return 204;
    return 404;
}

static void serve(int fd) {
    char request[MAX_HEADER + 1];
    usize used = 0;
    int head = 0, code;
    for (;;) {
        isize count;
        if (used == MAX_HEADER) { respond(fd, 431, 0); return; }
        count = net:receive(fd, request + used, MAX_HEADER - used);
        if (count < 0 && net:interrupted()) continue;
        if (count < 0) {
            if (net:timed_out()) respond(fd, 408, 0);
            return;
        }
        if (!count) return;
        {
            String received = { request + used, (usize)count, 1 };
            String zero = { "\0", 1, 1 };
            if (received:find(zero) >= 0) { respond(fd, 400, 0); return; }
        }
        used += (usize)count;
        request[used] = 0;
        if (find_text(request, "\r\n\r\n")) break;
    }
    code = parse_request(request, &head);
    respond(fd, code, head);
}

static void *worker(void *argument) {
    Client *client = argument;
    int fd = client->fd;
    char drain[1024];
    usize drained = 0;
    mem:dealloc(client);
    serve(fd);
    /* Finish sending before discarding a bounded amount of unread input.
       This avoids resetting clients that sent a body or pipelined request. */
    net:shutdown_write(fd);
    while (drained < 65536) {
        isize count = net:receive(fd, drain, sizeof(drain));
        if (count < 0 && net:interrupted()) continue;
        if (count <= 0) break;
        drained += (usize)count;
    }
    net:close_socket(fd);
    if (!clients_mutex:lock()) {
        --clients_active;
        clients_mutex:unlock();
    }
    return 0;
}

int main(int argc, char **argv) {
    int listener, port = 8080;
    if (argc > 2) { io:error("usage: http-server [port]"); return 1; }
    if (argc == 2) {
        if (!os:parse_port(argv[1], &port)) { io:error("invalid port"); return 1; }
    }
    if (clients_mutex:init()) { io:error("mutex initialization failed"); return 1; }
    listener = net:listen_loopback(port, 64, &port);
    if (listener < 0) { io:error_system("listen"); return 1; }
    io:print("Listening on 127.0.0.1:");
    io:print_unsigned((unsigned int)port);
    io:println("");
    io:flush();
    for (;;) {
        int fd = net:accept_client(listener);
        Client *client;
        Thread thread = { 0 };
        if (fd < 0) {
            if (net:interrupted()) continue;
            io:error_system("accept"); break;
        }
        if (net:set_timeout(fd, CLIENT_TIMEOUT)) {
            net:close_socket(fd); continue;
        }
        if (clients_mutex:lock()) { net:close_socket(fd); break; }
        if (clients_active >= MAX_CLIENTS) {
            clients_mutex:unlock();
            reject_client(fd);
            continue;
        }
        ++clients_active;
        clients_mutex:unlock();
        client = mem:alloc(sizeof(Client));
        if (!client) {
            if (!clients_mutex:lock()) { --clients_active; clients_mutex:unlock(); }
            reject_client(fd); continue;
        }
        client->fd = fd;
        if (thread:start(worker, client)) {
            mem:dealloc(client);
            if (!clients_mutex:lock()) { --clients_active; clients_mutex:unlock(); }
            reject_client(fd); continue;
        }
        if (thread:detach()) thread:join(0);
    }
    net:close_socket(listener);
    return 1;
}
