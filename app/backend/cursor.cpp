// cursor.cpp —— UDP5665 光标口子（纯协议适配器，渲染不在这）
//
// 数据流：
//   orbital-client(被控端) encodeCursor --UDP5665--> 本文件解析
//     -> LI_CURSOR_UPDATE -> Session::clCursorUpdate（qiin 现成：mailbox +
//        SDL 事件回主线程）-> SdlInputHandler::updateRemoteCursor
//        （渲染/形状分类器/原生光标替换，全平台线程安全）。
//
// 本文件只做传输：收包、seq 去重、PNG 解码、转 BGRA8888。
// 不调用任何 SDL 渲染接口——那是 qiin 链在主线程的事。
//
// 发送端约定（orbital-client encodeCursor）：
//   type=2 位图帧（现行）：[seq:u32][2:u8][hotX:u16][hotY:u16][nameLen:u8][name]
//                          [imgLen:u32][PNG][desktopW:u16][desktopH:u16]
//     尾部4字节 = 被控端桌面物理尺寸（渲染端据此缩放光标；随帧自愈，
//     分辨率切换后的下一个形状变化帧即携带新尺寸）。
//   type=1 旧位图格式（兼容）；type=0 已废弃（尺寸不再走独立包，
//   仅对旧发送端保留 "desktop:WxH" 解析作为过渡兜底）。

// windows.h 的 min/max 宏会吃掉 std::min/std::max（MSVC C2589），
// 必须在包含 Limelight.h/winsock2.h 之前定义（与 dxva2.cpp 等一致）。
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif

#include <Limelight.h>

#include <QImage>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
typedef int socklen_t;
#else
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

struct CursorMessage
{
    uint32_t seq = 0;
    std::vector<uint8_t> data;
};

// sink 由 session.cpp 注入：Session::clCursorUpdate 的薄封装
using CursorSink = std::function<void(const LI_CURSOR_UPDATE&)>;

std::mutex g_mtx;
std::condition_variable g_cv;
CursorMessage g_current;
CursorMessage g_newest;
std::atomic<bool> g_running{ false };
CursorSink g_sink; // guarded by g_mtx

// 被控端桌面物理尺寸（type2 帧尾提供；旧 type0 "desktop:WxH" 过渡兜底）
std::atomic<int> g_hostW{ 0 };
std::atomic<int> g_hostH{ 0 };
// 本次视频流的尺寸（session.cpp 在 Session::start 时设置）
std::atomic<int> g_streamW{ 0 };
std::atomic<int> g_streamH{ 0 };

// 诊断插桩：墙钟时间戳（与 host 端 gui.out.log 的毫秒时间直接对齐）
std::string diagTs()
{
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto t = system_clock::to_time_t(now);
    const auto ms = duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000;
    char buf[24];
    std::strftime(buf, sizeof(buf), "%H:%M:%S", std::localtime(&t));
    const std::string msStr =
        (ms < 10 ? "00" : ms < 100 ? "0" : "") + std::to_string(ms);
    return std::string(buf) + "." + msStr;
}

void setCursorStreamSize(int w, int h)
{
    g_streamW = w;
    g_streamH = h;
}

void setCursorSink(CursorSink sink)
{
    std::lock_guard<std::mutex> lock(g_mtx);
    g_sink = std::move(sink);
}

// 标准形状 ID 表（与 input.cpp 的 nativeShapeFromCursorId 保持一致）：
// 1=arrow 2=ibeam 3=hand 4=wait 5=appstarting 6=size-we 7=size-ns 8=size-nwse 9=size-nesw
// 10=crosshair 11=size-all(move) 12=no(not-allowed)
// 10-12 是 SDL 系统光标在 Win/Linux/macOS 三端的共同预设（SDL_SYSTEM_CURSOR_CROSSHAIR /
// SIZEALL / NO），发送端 cursor_windows.go 的 cursorMap 早就在发这三个名字，此前因表里
// 没有而落到 shapeId=0 走位图。
uint32_t cursorShapeIdFromName(const std::string& name)
{
    static const std::map<std::string, uint32_t> table = {
        { "default", 1 },     { "text", 2 },       { "pointer", 3 },   { "wait", 4 },
        { "progress", 5 },    { "ew-resize", 6 },  { "ns-resize", 7 }, { "nwse-resize", 8 },
        { "nesw-resize", 9 }, { "crosshair", 10 }, { "move", 11 },     { "not-allowed", 12 },
    };
    const auto it = table.find(name);
    return it != table.end() ? it->second : 0;
}

// 把一条位图消息转成 LI_CURSOR_UPDATE 喂给 qiin 的链。
// clCursorUpdate 在调用内立即拷贝像素，这里栈上的数据是安全的。
void feedCursorMessage(const CursorMessage& msg)
{
    CursorSink sink;
    {
        std::lock_guard<std::mutex> lock(g_mtx);
        sink = g_sink;
    }
    if (!sink || msg.data.empty()) {
        return;
    }

    if (msg.data[0] != 1 && msg.data[0] != 2) {
        // type0 = 旧 orbitd 的纯名字帧，两端早已废弃。
        // 保留一个元数据约定："desktop:WxH" 携带被控端桌面物理尺寸
        // （渲染端据此缩放光标）。其他名字没有对应渲染概念，忽略。
        if (msg.data.size() > 10 && msg.data.size() <= 6 + 64) {
            const std::string name(reinterpret_cast<const char*>(&msg.data[6]), msg.data[5]);
            if (name.rfind("desktop:", 0) == 0) {
                int w = 0, h = 0;
                if (std::sscanf(name.c_str() + 8, "%dx%d", &w, &h) == 2 && w > 0 && h > 0) {
                    g_hostW = w;
                    g_hostH = h;
                    std::cout << "[CursorUDP] host desktop " << w << "x" << h << std::endl;
                    return;
                }
            }
        }
        static std::atomic<bool> warned{ false };
        if (!warned.exchange(true)) {
            std::cout << "[CursorUDP] ignore legacy type0 cursor frame" << std::endl;
        }
        return;
    }
    if (msg.data.size() < 9) {
        return;
    }

    // 帧格式（两端自有约定，见 orbital-client encodeCursor）：
    //   type2: [seq:u32][2:u8][hotX:u16][hotY:u16][nameLen:u8][name][imgLen:u32][png]
    //          [desktopW:u16][desktopH:u16]  ← 帧尾桌面尺寸（新）
    //   type1: [seq:u32][1:u8][hotX:u16][hotY:u16][imgLen:u32][png]   (旧格式，兼容)
    size_t imgLenOff = 0;
    uint32_t shapeId = 0;
    std::string name;
    if (msg.data[0] == 2) {
        if (msg.data.size() < 6) {
            return;
        }
        const size_t nameLen = msg.data[5];
        if (msg.data.size() < 6 + nameLen + 4) {
            return;
        }
        name.assign(reinterpret_cast<const char*>(&msg.data[6]), nameLen);
        shapeId = cursorShapeIdFromName(name);
        imgLenOff = 6 + nameLen;

        // 每种形状只打一次日志，用来确认发送端到底把名字发上来了没有
        static std::mutex seenMtx;
        static std::map<uint32_t, bool> seen;
        std::lock_guard<std::mutex> seenLock(seenMtx);
        if (!seen[shapeId]) {
            seen[shapeId] = true;
            std::cout << "[CursorUDP] shapeId=" << shapeId << " name=\"" << name << "\""
                      << std::endl;
        }
    } else if (msg.data[0] == 1) {
        imgLenOff = 5;
    }

    const uint16_t hotX = uint16_t(msg.data[1]) | (uint16_t(msg.data[2]) << 8);
    const uint16_t hotY = uint16_t(msg.data[3]) | (uint16_t(msg.data[4]) << 8);
    const uint32_t imgLen =
        uint32_t(msg.data[imgLenOff]) | (uint32_t(msg.data[imgLenOff + 1]) << 8) |
        (uint32_t(msg.data[imgLenOff + 2]) << 16) | (uint32_t(msg.data[imgLenOff + 3]) << 24);
    if (imgLen == 0 || msg.data.size() < imgLenOff + 4 + imgLen) {
        return;
    }
    const size_t pngOff = imgLenOff + 4;

    // 帧尾桌面尺寸（type2 新格式）：[PNG 之后 u16 LE width][u16 LE height]。
    // 随帧自愈：分辨率切换后的下一个形状变化帧即携带新尺寸。
    // 旧发送端无此尾巴 → 保持已知值（过渡期由旧 type0 路径兜底）。
    const size_t tailOff = pngOff + imgLen;
    if (msg.data.size() >= tailOff + 4) {
        const int dw = int(msg.data[tailOff]) | (int(msg.data[tailOff + 1]) << 8);
        const int dh = int(msg.data[tailOff + 2]) | (int(msg.data[tailOff + 3]) << 8);
        if (dw > 0 && dh > 0 && (dw != g_hostW.load() || dh != g_hostH.load())) {
            g_hostW = dw;
            g_hostH = dh;
            std::cout << "[CursorUDP] host desktop " << dw << "x" << dh
                      << " (frame tail)" << std::endl;
        }
    }

    QImage img;
    if (!img.loadFromData(QByteArray(reinterpret_cast<const char*>(&msg.data[pngOff]), int(imgLen)),
                          "PNG")) {
        std::cout << "[CursorUDP] PNG decode failed, len=" << imgLen << std::endl;
        return;
    }
    // LE 上 Format_ARGB32 的内存布局就是 BGRA8888，正好是 qiin 链要求的格式
    img = img.convertToFormat(QImage::Format_ARGB32);

    int w = img.width();
    int h = img.height();
    int hx = hotX;
    int hy = hotY;
    if (w <= 0 || h <= 0) {
        return;
    }

    // 视频是被控端桌面缩到客户端分辨率后的画面，光标位图却是桌面原始像素，
    // 不缩放会明显偏大。宿主桌面尺寸由元数据包提供，按"等比适配"缩放。
    const int hostW = g_hostW.load();
    const int hostH = g_hostH.load();
    const int streamW = g_streamW.load();
    const int streamH = g_streamH.load();
    if (hostW > 0 && hostH > 0 && streamW > 0 && streamH > 0) {
        const double sx = double(streamW) / hostW;
        const double sy = double(streamH) / hostH;
        const double sc = std::min(sx, sy);
        if (sc > 0.05 && sc < 3.0) {
            const int nw = std::max(1, int(std::lround(w * sc)));
            const int nh = std::max(1, int(std::lround(h * sc)));
            if (nw != w || nh != h) {
                img = img.scaled(nw, nh, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
                hx = int(std::lround(hx * sc));
                hy = int(std::lround(hy * sc));
                w = nw;
                h = nh;
                std::cout << "[CursorUDP] scaled cursor to " << w << "x" << h << " (host " << hostW
                          << "x" << hostH << ", stream " << streamW << "x" << streamH << ")"
                          << std::endl;
            }
        }
    }
    if (w > 0xFFFF || h > 0xFFFF) {
        return;
    }

    // 诊断插桩：帧进入渲染链前的全量字段（到达时间 ≈ 本行时间）
    std::cout << "[CursorDiag " << diagTs() << "] frame seq=" << msg.seq
              << " type=" << int(msg.data[0]) << " shapeId=" << shapeId
              << " name=\"" << name << "\" img=" << imgLen
              << " " << w << "x" << h << " hot=(" << hx << "," << hy << ")"
              << " -> sink" << std::endl;

    // qiin 链校验 bgra.size() == w*h*4 且按 w*4 步长读取：必须紧凑打包
    QByteArray pixels;
    if (img.bytesPerLine() == w * 4) {
        pixels = QByteArray(reinterpret_cast<const char*>(img.constBits()), w * h * 4);
    } else {
        pixels.resize(w * h * 4);
        for (int y = 0; y < h; ++y) {
            std::memcpy(pixels.data() + size_t(y) * size_t(w) * 4, img.constScanLine(y),
                        size_t(w) * 4);
        }
    }

    LI_CURSOR_UPDATE update{};
    update.flags = LI_CURSOR_UPDATE_FLAG_SHAPE | LI_CURSOR_UPDATE_FLAG_VISIBLE;
    update.shapeId = shapeId;
    update.width = uint16_t(w);
    update.height = uint16_t(h);
    // updateRemoteCursor 校验热点必须落在 [0,w-1]x[0,h-1]，越界钳掉
    update.hotspotX = int16_t(std::min<int>(hx, w - 1));
    update.hotspotY = int16_t(std::min<int>(hy, h - 1));
    update.pixels = reinterpret_cast<const uint8_t*>(pixels.constData());
    update.pixelDataLength = uint32_t(pixels.size());

    sink(update);
}

void udpThreadFunc(uint16_t port)
{
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = INADDR_ANY;
    // bind 失败通常只是上一个会话的 moonlight 实例还没退出、端口被它占着。
    // 旧实现直接放弃，整个会话就再也收不到光标包（光标僵死/不变形）。
    // 这里重试等旧实例退出：每 0.5s 一次，最多 20 次（10s 足够进程收尾）。
    int sock = -1;
    for (int attempt = 0; attempt < 20; ++attempt) {
        if (sock >= 0) {
#ifdef _WIN32
            closesocket(sock);
#else
            close(sock);
#endif
        }
        sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (sock < 0) {
            std::cout << "[CursorUDP] socket() failed" << std::endl;
            return;
        }
        if (bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
            break;
        }
        if (attempt == 0) {
            std::cout << "[CursorUDP] bind " << port
                      << " failed, retrying until the previous instance exits..." << std::endl;
        }
        sock = -1; // will be recreated next iteration
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    if (sock < 0) {
        std::cout << "[CursorUDP] bind " << port << " failed after retries" << std::endl;
        return;
    }
    std::cout << "[CursorUDP] listening on :" << port << std::endl;

    uint8_t buffer[65536];
    while (g_running) {
        sockaddr_in from{};
        socklen_t fromLen = sizeof(from);
        const int n = recvfrom(sock, reinterpret_cast<char*>(buffer), sizeof(buffer), 0,
                               reinterpret_cast<sockaddr*>(&from), &fromLen);
        if (n < 5) {
            continue;
        }
        CursorMessage msg;
        // 发送端 Go 侧 binary.LittleEndian 写 seq
        std::memcpy(&msg.seq, buffer, sizeof(msg.seq));
        msg.data.assign(buffer + 4, buffer + n);
        {
            std::lock_guard<std::mutex> lock(g_mtx);
            // 与旧实现一致：只接受比当前和已见都新的 seq（乱序/重放丢弃）
            if (msg.seq > g_current.seq && msg.seq > g_newest.seq) {
                g_newest = std::move(msg);
                g_cv.notify_one();
            }
            else {
                // 诊断插桩：被 seq 门丢弃的帧（乱序/重放）
                std::cout << "[CursorDiag " << diagTs() << "] gate REJECT seq=" << msg.seq
                          << " cur=" << g_current.seq << " newest=" << g_newest.seq
                          << std::endl;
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

void processThreadFunc()
{
    while (g_running) {
        CursorMessage msg;
        {
            std::unique_lock<std::mutex> lock(g_mtx);
            g_cv.wait(lock, [] { return g_newest.seq > g_current.seq || !g_running; });
            if (!g_running) {
                break;
            }
            msg = g_newest;
            g_current = msg;
        }
        feedCursorMessage(msg);
    }
}

} // namespace

// —— 对外接口：session.cpp 在 Session::start() 里调用 ——

// 进程内只启动一次；两次会话间服务保持存活（发送端只在会话期发包）。
void startCursorServer(uint16_t port)
{
    static std::once_flag once;
    std::call_once(once, [port] {
        g_running = true;
        std::thread(udpThreadFunc, port).detach();
        std::thread(processThreadFunc).detach();
    });
}
