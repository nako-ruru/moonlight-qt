#include <SDL.h>
#include <QtGui/QImage>
#include <QtGui/QPixmap>
#include <QtGui/QBitmap>
#include <QtCore/QBuffer>
#include <QtCore/QByteArray>
#include <QtCore/QDebug>
#include <SDL_syswm.h>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <vector>
#include <map>
#include <string>
#include <cstring>
#include <iostream>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef int socklen_t;
#pragma comment(lib, "ws2_32.lib")
#else
#include <sys/socket.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <unistd.h>
#endif

struct CursorMessage {
    uint32_t seq;
    std::vector<uint8_t> data;
};

static std::map<std::string, SDL_SystemCursor> cursor_map = {
    {"default", SDL_SYSTEM_CURSOR_ARROW},
    {"text", SDL_SYSTEM_CURSOR_IBEAM},
    {"wait", SDL_SYSTEM_CURSOR_WAIT},
    {"progress", SDL_SYSTEM_CURSOR_WAITARROW},
    {"crosshair", SDL_SYSTEM_CURSOR_CROSSHAIR},
    {"nwse-resize", SDL_SYSTEM_CURSOR_SIZENWSE},
    {"nesw-resize", SDL_SYSTEM_CURSOR_SIZENESW},
    {"ew-resize", SDL_SYSTEM_CURSOR_SIZEWE},
    {"ns-resize", SDL_SYSTEM_CURSOR_SIZENS},
    {"move", SDL_SYSTEM_CURSOR_SIZEALL},
    {"not-allowed", SDL_SYSTEM_CURSOR_NO},
    {"pointer", SDL_SYSTEM_CURSOR_HAND},
};

static std::mutex mtx;
static std::condition_variable cv;
static CursorMessage current_cursor{};
static CursorMessage newest_cursor{};
static std::atomic<bool> running{ false };

static SDL_Cursor* createBitmapCursor(const std::vector<uint8_t>& data) {
    std::cout << "[BitmapCursor] createBitmapCursor called, data_len=" << data.size() << std::endl;

    if (data.size() < 9) {
        std::cout << "[BitmapCursor] Data too short, returning nullptr" << std::endl;
        return nullptr;
    }

    uint16_t hotX = data[1] | (data[2] << 8);
    uint16_t hotY = data[3] | (data[4] << 8);
    uint32_t img_len = data[5] | (data[6] << 8) | (data[7] << 16) | (data[8] << 24);

    std::cout << "[BitmapCursor] Parsed hotX=" << hotX << ", hotY=" << hotY << ", img_len=" << img_len << std::endl;

    if (data.size() < 9 + img_len) {
        std::cout << "[BitmapCursor] Data smaller than expected image length, returning nullptr" << std::endl;
        return nullptr;
    }

    QByteArray ba(reinterpret_cast<const char*>(&data[9]), img_len);
    QImage img;
    if (!img.loadFromData(ba, "PNG")) {
        std::cout << "[BitmapCursor] Failed to load QImage from WebP data" << std::endl;
        return nullptr;
    }
    img = img.convertToFormat(QImage::Format_RGBA8888);

    SDL_Surface* surface = SDL_CreateRGBSurfaceWithFormatFrom(
        (void*)img.bits(),
        img.width(), img.height(),
        32,
        img.bytesPerLine(),
        SDL_PIXELFORMAT_RGBA32
    );

    if (!surface) {
        std::cout << "[BitmapCursor] Failed to create SDL_Surface" << std::endl;
        return nullptr;
    }

    SDL_Cursor* cursor = SDL_CreateColorCursor(surface, hotX, hotY);
    if (!cursor) {
        std::cout << "[BitmapCursor] Failed to create SDL_Cursor" << std::endl;
    }
    else {
        std::cout << "[BitmapCursor] Created cursor successfully, hotX=" << hotX
            << ", hotY=" << hotY << ", width=" << img.width() << ", height=" << img.height()
            << ", img_len=" << img_len << std::endl;
    }

    SDL_FreeSurface(surface);
    return cursor;
}

static void setCursor(const CursorMessage& msg) {
    SDL_Cursor* newCursor = nullptr;
    if (msg.data.empty()) return;

    if (msg.data[0] == 0) {
        if (msg.data.size() > 2) {
            size_t name_len = msg.data[5];
            std::string name((char*)&msg.data[6], name_len);
            std::cout << "[SDL] System cursor read: " << msg.seq << ";" << msg.data.size() << ";" << name_len << "; " << name << std::endl;
            auto it = cursor_map.find(name);
            if (it != cursor_map.end()) {
                newCursor = SDL_CreateSystemCursor(it->second);
                std::cout << "[SDL] System cursor set: " << name << std::endl;
            }
        }
    }
    else {
        newCursor = createBitmapCursor(msg.data);
        if (newCursor) {
            std::cout << "[SDL] Bitmap cursor set, data_len=" << msg.data.size() << std::endl;
        }
    }

    if (newCursor) {
        SDL_SetCursor(newCursor);
        SDL_ShowCursor(SDL_ENABLE);
    }


        std::lock_guard<std::mutex> lock(mtx);
        current_cursor = msg;
}

static void udpThreadFunc(uint16_t port) {
#ifdef _WIN32
    WSADATA wsaData;
    WSAStartup(MAKEWORD(2, 2), &wsaData);
#endif

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) return;

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(sock, (sockaddr*)&addr, sizeof(addr)) < 0) {
#ifdef _WIN32
        closesocket(sock);
#else
        close(sock);
#endif
        return;
    }

    uint8_t buffer[65536];
    while (running) {
        sockaddr_in client_addr{};
        socklen_t addr_len = sizeof(client_addr);
        int n = recvfrom(sock, (char*)buffer, sizeof(buffer), 0,
            (sockaddr*)&client_addr, &addr_len);
        if (n > 0) {
            std::cout << "[UDP] Received packet len=" << n << std::endl;
            CursorMessage msg{};
            if (n >= 5) {
                msg.seq = *(uint32_t*)buffer;
                msg.data.assign(buffer + 4, buffer + n);
                std::cout << "[UDP] CursorMessage seq=" << msg.seq << ", data_len=" << msg.data.size() << std::endl;

                std::lock_guard<std::mutex> lock(mtx);
                if (msg.seq > current_cursor.seq && msg.seq > newest_cursor.seq) {
                    newest_cursor = msg;
                    std::cout << "[UDP] Newest cursor updated seq=" << newest_cursor.seq << std::endl;
                    cv.notify_one();
                }
            }
        }
    }

#ifdef _WIN32
    closesocket(sock);
    WSACleanup();
#else
    close(sock);
#endif
}

static void processThreadFunc() {
    while (running) {
        std::unique_lock<std::mutex> lock(mtx);
        cv.wait(lock, []() { return newest_cursor.seq > current_cursor.seq || !running; });
        if (!running) break;
        CursorMessage msg = newest_cursor;
        lock.unlock();
        setCursor(msg);
    }
}

void startCursorServer(uint16_t port) {
    running = true;
    std::thread udpThread(udpThreadFunc, port);
    std::thread processThread(processThreadFunc);
    udpThread.detach();
    processThread.detach();
}

void stopCursorServer() {
    running = false;
    cv.notify_all();
}
