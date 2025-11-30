#include <iostream>
#include <thread>
#include <chrono>
#include <cstring>
#include <sys/shm.h>
#include <sys/sem.h>
#include <errno.h>
#include "opencv2/core/core.hpp"
#include "opencv2/highgui/highgui.hpp"
#include "opencv2/imgproc/imgproc.hpp"

#include "../include/common.h"

// RK MPP 头文件
#include <rockchip/rk_mpi.h>
#include <rockchip/mpp_log.h>
#include <rockchip/mpp_frame.h>
#include <rockchip/mpp_packet.h>
#include <rockchip/mpp_buffer.h>
#include <rockchip/mpp_meta.h>
// RGA 头文件
#include <rga/im2d.h>
#include <rga/RgaUtils.h>

// ffmpeg
extern "C" {
    #include <libavcodec/avcodec.h>
    #include <libavformat/avformat.h>
    #include <libavdevice/avdevice.h>
    #include <libavutil/opt.h>
    #include <libavutil/imgutils.h>
    #include <libswscale/swscale.h>
    }

#define WIDTH IMG_WIDTH   // 640
#define HEIGHT IMG_HEIGHT // 512
#define BITRATE 2000000
// MPP相关变量
MppCtx mpp_ctx = NULL;
MppApi *mpp_mpi = NULL;
MppEncCfg mpp_cfg = NULL;

FILE *output_file = NULL;

static volatile bool g_stop = false;
void sigint_handler(int) { g_stop = true; }


// 针对从灰度图得到的图像转换为 NV12 格式
void bgr_to_nv12(const uint8_t* bgr_data, uint8_t* nv12_data, int width, int height) {
    const int y_size = width * height;
    uint8_t* y_plane  = nv12_data;
    uint8_t* uv_plane = nv12_data + y_size;
    const uint8_t* p = bgr_data;
    for (int i = 0; i < height; ++i) {
        uint8_t* y_row = y_plane + i * width;
        for (int j = 0; j < width; ++j) {
            y_row[j] = p[0]; 
            p += 3;
        }
    }
    std::memset(uv_plane, 128, y_size / 2);
}
// 调用rga 做resize
int rga_resize(const uint8_t* src_buf, uint8_t* dst_buf, 
    int src_width, int src_height, int src_format,
    int dst_width, int dst_height, int dst_format) {
    rga_buffer_t src_img, dst_img;
    rga_buffer_handle_t src_handle, dst_handle;
    int ret = 0;

    memset(&src_img, 0, sizeof(src_img));
    memset(&dst_img, 0, sizeof(dst_img));

    int src_buf_size = src_width * src_height * get_bpp_from_format(src_format);
    int dst_buf_size = dst_width * dst_height * get_bpp_from_format(dst_format);

    src_handle = importbuffer_virtualaddr((void*)src_buf, src_buf_size);
    dst_handle = importbuffer_virtualaddr(dst_buf, dst_buf_size);
    if (src_handle == 0 || dst_handle == 0) {
        printf("importbuffer failed!\n");
        return -1;
    }

    src_img = wrapbuffer_handle(src_handle, src_width, src_height, src_format);
    dst_img = wrapbuffer_handle(dst_handle, dst_width, dst_height, dst_format);

    ret = imcheck(src_img, dst_img, {}, {});
    if (IM_STATUS_NOERROR != ret) {
        printf("%d, check error! %s", __LINE__, imStrError((IM_STATUS)ret));
        return -1;
    }

    ret = imresize(src_img, dst_img);
    if (ret != IM_STATUS_SUCCESS) {
        printf("RGA resize failed, %s\n", imStrError((IM_STATUS)ret));
        return -1;
    }

    if (src_handle)
        releasebuffer_handle(src_handle);
    if (dst_handle)
        releasebuffer_handle(dst_handle);

    return 0;
}

//初始化 rtsp
int init_rtsp(const std::string& rtsp_url, AVFormatContext*& output_ctx, AVStream*& stream, AVCodecContext*& codec_ctx) {
    // 创建输出上下文
    if (avformat_alloc_output_context2(&output_ctx, nullptr, "mpegts", rtsp_url.c_str()) < 0) {
        std::cerr << "无法创建输出上下文" << std::endl;
        return -1;
    }

    // 创建流
    stream = avformat_new_stream(output_ctx, nullptr);
    if (!stream) {
        std::cerr << "无法创建流" << std::endl;
        avformat_free_context(output_ctx);
        return -1;
    }
    
    // 从 codec context 复制参数到流
    if (avcodec_parameters_from_context(stream->codecpar, codec_ctx) < 0) {
        std::cerr << "无法复制编码参数" << std::endl;
        avformat_free_context(output_ctx);
        return -1;
    }
    
    stream->time_base = codec_ctx->time_base;

    // 打开输出
    if (!(output_ctx->oformat->flags & AVFMT_NOFILE)) {
        if (avio_open(&output_ctx->pb, output_ctx->url, AVIO_FLAG_WRITE) < 0) {
            std::cerr << "无法打开输出URL: " << output_ctx->url << std::endl;
            avformat_free_context(output_ctx);
            return -1;
        }
    }

    // 写入头部 - 不要传入编码器选项
    if (avformat_write_header(output_ctx, nullptr) < 0) {
        std::cerr << "无法写入输出头" << std::endl;
        if (output_ctx->pb) {
            avio_closep(&output_ctx->pb);
        }
        avformat_free_context(output_ctx);
        return -1;
    }

    return 0;
}

// 关闭 RTSP 流
void close_rtsp(AVFormatContext* output_ctx) {
    if (output_ctx && !(output_ctx->oformat->flags & AVFMT_NOFILE)) {
        avio_closep(&output_ctx->pb);
    }
    avformat_free_context(output_ctx);
}



int init_mpp_encoder() {
    MPP_RET ret = MPP_OK;
    ret = mpp_create(&mpp_ctx, &mpp_mpi);
    if (ret != MPP_OK) {
        fprintf(stderr, "创建MPP上下文失败: %d\n", ret);
        return -1;
    }
    ret = mpp_init(mpp_ctx, MPP_CTX_ENC, MPP_VIDEO_CodingHEVC);
    if (ret != MPP_OK) {
        fprintf(stderr, "初始化MPP编码器失败: %d\n", ret);
        mpp_destroy(mpp_ctx);
        mpp_ctx = NULL;
        return -1;
    }
    ret = mpp_enc_cfg_init(&mpp_cfg);
    if (ret != MPP_OK) {
        fprintf(stderr, "创建编码配置失败: %d\n", ret);
        mpp_destroy(mpp_ctx);
        mpp_ctx = NULL;
        return -1;
    }
    mpp_enc_cfg_set_s32(mpp_cfg, "prep:width", WIDTH);
    mpp_enc_cfg_set_s32(mpp_cfg, "prep:height", HEIGHT);
    mpp_enc_cfg_set_s32(mpp_cfg, "prep:hor_stride", WIDTH);
    mpp_enc_cfg_set_s32(mpp_cfg, "prep:ver_stride", HEIGHT);
    mpp_enc_cfg_set_s32(mpp_cfg, "prep:format", MPP_FMT_YUV420SP);
    mpp_enc_cfg_set_s32(mpp_cfg, "rc:mode", MPP_ENC_RC_MODE_CBR);
    mpp_enc_cfg_set_s32(mpp_cfg, "rc:bps_target", BITRATE);
    mpp_enc_cfg_set_s32(mpp_cfg, "rc:bps_max", BITRATE * 3 / 2);
    mpp_enc_cfg_set_s32(mpp_cfg, "rc:bps_min", BITRATE / 2);
    mpp_enc_cfg_set_s32(mpp_cfg, "rc:fps_in_flex", 1);
    mpp_enc_cfg_set_s32(mpp_cfg, "rc:fps_in_num", Video_Fps);
    mpp_enc_cfg_set_s32(mpp_cfg, "rc:fps_in_denom", 1);
    mpp_enc_cfg_set_s32(mpp_cfg, "rc:fps_out_flex", 0);
    mpp_enc_cfg_set_s32(mpp_cfg, "rc:fps_out_num", Video_Fps);
    mpp_enc_cfg_set_s32(mpp_cfg, "rc:fps_out_denom", 1);
    mpp_enc_cfg_set_s32(mpp_cfg, "rc:gop", Video_Fps * 2);
    mpp_enc_cfg_set_s32(mpp_cfg, "rc:bframes", 0);
    ret = mpp_mpi->control(mpp_ctx, MPP_ENC_SET_CFG, mpp_cfg);
    if (ret != MPP_OK) {
        fprintf(stderr, "应用编码配置失败: %d\n", ret);
        mpp_enc_cfg_deinit(mpp_cfg);
        mpp_cfg = NULL;
        mpp_destroy(mpp_ctx);
        mpp_ctx = NULL;
        return -1;
    }
    return 0;
}



int encode_frame(cv::Mat& img, AVFormatContext* output_ctx, AVStream* stream,
    AVCodecContext* codec_ctx, MppBuffer frame_buf, int64_t& pts_counter) {
    static uint8_t temp_buffer[FRAME_BYTES];

    // BGR 转 NV12 - 直接写入MPP缓冲区，减少一次内存拷贝
    void* buf_ptr = mpp_buffer_get_ptr(frame_buf);
    if (buf_ptr == nullptr) {
        std::cerr << "Failed to get buffer pointer" << std::endl;
        return -1;
    }

    bgr_to_nv12(img.data, (uint8_t*)buf_ptr, WIDTH, HEIGHT);

    // 初始化MPP帧
    MppFrame frame = NULL;
    MPP_RET ret = mpp_frame_init(&frame);
    if (ret != MPP_OK || frame == NULL) {
        std::cerr << "Failed to initialize MPP frame: " << ret << std::endl;
        return -1;
    }

    // 设置帧参数
    mpp_frame_set_width(frame, WIDTH);
    mpp_frame_set_height(frame, HEIGHT);
    mpp_frame_set_hor_stride(frame, WIDTH);
    mpp_frame_set_ver_stride(frame, HEIGHT);
    mpp_frame_set_fmt(frame, MPP_FMT_YUV420SP);
    mpp_frame_set_buffer(frame, frame_buf);
    mpp_frame_set_eos(frame, 0);

    // 发送帧到编码器
    ret = mpp_mpi->encode_put_frame(mpp_ctx, frame);
    if (ret != MPP_OK) {
        std::cerr << "Failed to put frame: " << ret << std::endl;
        mpp_frame_deinit(&frame);
        return -1;
    }

    mpp_frame_deinit(&frame);

    // 获取所有可用的编码包（支持异步编码）
    int packet_count = 0;
    while (packet_count < 5) { // 限制最多处理5个包，防止无限循环
        MppPacket packet = NULL;
        ret = mpp_mpi->encode_get_packet(mpp_ctx, &packet);

        if (ret != MPP_OK || !packet) {
            break;
        }

        size_t packet_len = mpp_packet_get_length(packet);
        void* packet_pos = mpp_packet_get_pos(packet);

        if (packet_len > 0 && packet_pos) {
            // 分配AVPacket
            AVPacket* pkt = av_packet_alloc();
            if (!pkt) {
                std::cerr << "Failed to allocate AVPacket!" << std::endl;
                mpp_packet_deinit(&packet);
                return -1;
            }

            // 分配并拷贝数据
            uint8_t* data_copy = (uint8_t*)av_malloc(packet_len);
            if (!data_copy) {
                av_packet_free(&pkt);
                mpp_packet_deinit(&packet);
                return -1;
            }

            memcpy(data_copy, packet_pos, packet_len);
            av_packet_from_data(pkt, data_copy, packet_len);

            // 设置包参数
            pkt->stream_index = stream->index;
            pkt->pts = pts_counter;
            pkt->dts = pts_counter;
            av_packet_rescale_ts(pkt, codec_ctx->time_base, stream->time_base);
            // 检查是否为关键帧（从MPP包获取，而不是手动标记）
            // if (mpp_packet_get_flag(packet) & MPP_PACKET_FLAG_INTRA) {
            //    pkt->flags |= AV_PKT_FLAG_KEY;
            // }

            pts_counter++;

            // 时间戳转换
            av_packet_rescale_ts(pkt, codec_ctx->time_base, stream->time_base);

            // 写入输出流
            int write_ret = av_interleaved_write_frame(output_ctx, pkt);
            if (write_ret < 0) {
                char errbuf[128];
                av_strerror(write_ret, errbuf, sizeof(errbuf));
                std::cerr << "Failed to write packet: " << errbuf << std::endl;
            }

        av_packet_free(&pkt);
        packet_count++;
        }

        mpp_packet_deinit(&packet);
    }

    return 0;
}

void drawCrosshairAndCornerTicks(cv::Mat& img,
                                 int cx, int cy,
                                 int width = 30,
                                 int len_line = 20,
                                 int line_gap = 10,
                                 cv::Scalar color = cv::Scalar(255, 0, 0),
                                 int cross_thick = 2,
                                 int tick_thick = 1)
{
    // 可选：封装带裁剪的画线，避免越界
    auto draw_line = [&](cv::Point p1, cv::Point p2, int thickness) {
        cv::Point a = p1, b = p2;
        if (cv::clipLine(cv::Rect(0, 0, img.cols, img.rows), a, b)) {
            cv::line(img, a, b, color, thickness);
        }
    };

    // ---------- 1) 中空十字线 ----------
    draw_line(cv::Point(cx - len_line - line_gap, cy),
              cv::Point(cx - line_gap,            cy),
              cross_thick);
    draw_line(cv::Point(cx + line_gap,            cy),
              cv::Point(cx + len_line + line_gap, cy),
              cross_thick);
    draw_line(cv::Point(cx, cy - len_line - line_gap),
              cv::Point(cx, cy - line_gap),
              cross_thick);
    draw_line(cv::Point(cx, cy + line_gap),
              cv::Point(cx, cy + len_line + line_gap),
              cross_thick);

    // ---------- 2) 四角角标（L 形短线） ----------
    int half   = width / 2;   // 半边长
    int third  = width / 3;   // 角标长度
    int y_top    = cy - half;
    int y_bottom = cy + half;
    int x_left   = cx - half;
    int x_right  = cx + half;
    draw_line(cv::Point(x_right - third, y_top),   cv::Point(x_right, y_top),   tick_thick);
    draw_line(cv::Point(x_left, y_top),            cv::Point(x_left + third, y_top), tick_thick);
    draw_line(cv::Point(x_right - third, y_bottom), cv::Point(x_right, y_bottom), tick_thick);
    draw_line(cv::Point(x_left, y_bottom),          cv::Point(x_left + third, y_bottom), tick_thick);
    draw_line(cv::Point(x_right, y_top),    cv::Point(x_right, y_top + third),    tick_thick);
    draw_line(cv::Point(x_right, y_bottom), cv::Point(x_right, y_bottom - third), tick_thick);
    draw_line(cv::Point(x_left, y_top),     cv::Point(x_left, y_top + third),     tick_thick);
    draw_line(cv::Point(x_left, y_bottom),  cv::Point(x_left, y_bottom - third),  tick_thick);
}
// 共享内存访问类
class SharedMemoryAccess {
private:
    int coord_shm_id;                // 坐标数据的共享内存 ID
    struct SharedData* coord_data;   // 坐标数据指针
    int sem_id;                      // 信号量 ID
    
    int img_shm_fd;                  // 图像共享内存文件描述符
    void* img_shm_ptr;               // 图像共享内存指针
    size_t img_shm_size;             // 图像共享内存的大小
    struct Control* control;         // 控制结构体指针
    uint8_t* slots_base;             // 图像数据槽的基础指针
    uint64_t last_consumed_pos;      // 上次消费的图像数据位置
    
public:
    // 构造函数，初始化成员变量
    SharedMemoryAccess() : coord_shm_id(-1), coord_data(nullptr), sem_id(-1),
                          img_shm_fd(-1), img_shm_ptr(nullptr), img_shm_size(0),
                          control(nullptr), slots_base(nullptr), last_consumed_pos(0) {}

    // 析构函数，释放资源
    ~SharedMemoryAccess() {
        cleanup();  // 清理共享内存和资源
    }
    
    // 初始化函数，初始化坐标共享内存和图像共享内存
    bool init() {
        return init_coord_shm() && init_image_shm();  // 返回初始化结果
    }
    
    // 清理函数，释放所有资源
    void cleanup() {
        if (coord_data) {
            shmdt(coord_data);  // 断开坐标共享内存映射
            coord_data = nullptr;
        }
        
        if (img_shm_ptr) {
            close_shm(img_shm_ptr, img_shm_size, img_shm_fd);  // 关闭图像共享内存
            img_shm_ptr = nullptr;
            img_shm_fd = -1;
        }
    }
    
private:
    // 初始化坐标共享内存
    bool init_coord_shm() {
        coord_shm_id = shmget(SHM_KEY, sizeof(struct SharedData), 0666);  // 获取共享内存 ID
        if (coord_shm_id == -1) {
            perror("shmget failed for coordinate data");  // 如果失败，输出错误信息
            return false;
        }
        
        coord_data = (struct SharedData*)shmat(coord_shm_id, nullptr, 0);  // 映射坐标数据到进程空间
        if (coord_data == (struct SharedData*)-1) {
            perror("shmat failed for coordinate data");  // 如果映射失败，输出错误信息
            coord_data = nullptr;
            return false;
        }
        
        sem_id = semget(SEM_KEY, 1, 0666);  // 获取信号量 ID
        if (sem_id == -1) {
            perror("semget failed");  // 如果获取失败，输出错误信息
            return false;
        }
        
        return true;  // 初始化成功
    }
    
    // 初始化图像共享内存
    bool init_image_shm() {
        img_shm_size = total_shm_size_bytes();  // 获取图像共享内存的总大小
        int is_creator;
        
        img_shm_fd = shm_open_or_create(SHM_NAME, img_shm_size, &is_creator);  // 打开或创建图像共享内存
        if (img_shm_fd < 0) {
            std::cerr << "Failed to open image shared memory" << std::endl;  // 如果打开失败，输出错误信息
            return false;
        }
        
        img_shm_ptr = mmap_shm(img_shm_fd, img_shm_size);  // 映射图像共享内存
        if (!img_shm_ptr) {
            close(img_shm_fd);  // 如果映射失败，关闭文件描述符
            img_shm_fd = -1;
            return false;
        }
        
        control = (struct Control*)img_shm_ptr;  // 获取控制结构体指针
        slots_base = (uint8_t*)img_shm_ptr + sizeof(struct Control);  // 获取数据槽的基础指针
        
        return true;  // 初始化成功
    }
    
public:
    // 获取对齐的数据，返回图像帧及坐标
    bool get_aligned_data(uint8_t* frame_buffer, int& px, int& py, bool& has_coord) {
        has_coord = false;
        int current_seq = coord_data->sequence_number;
        for (int i = 0; i < RING_BUFFER_SIZE; ++i) {
            uint8_t* slot_ptr = get_slot_ptr(slots_base, i, slot_size_bytes());
            struct SlotHeader* header = reinterpret_cast<struct SlotHeader*>(slot_ptr);
            uint32_t status = __atomic_load_n(&header->status, __ATOMIC_ACQUIRE);
            uint64_t frame_id = __atomic_load_n(&header->frame_id, __ATOMIC_ACQUIRE);
            if (status == 2 && frame_id == current_seq) {
                uint8_t* frame_data = slot_ptr + sizeof(struct SlotHeader);  // 获取图像数据
                memcpy(frame_buffer, frame_data, FRAME_BYTES);  // 复制到帧缓冲区
                if (coord_data->updated) {
                    px = coord_data->px;
                    py = coord_data->py;
                    has_coord = true;
                }
                return true;  // 找到匹配的图像帧，返回成功
            }
        }
        return false;
    }
};

int main() {
    std::cout << "Step 1: 初始化共享内存..." << std::endl;
    SharedMemoryAccess shm_access;
    if (!shm_access.init()) {
        std::cerr << "Failed to initialize shared memory access" << std::endl;
        return -1;
    }
    
    std::cout << "Step 2: 初始化 MPP 编码器..." << std::endl;
    if (init_mpp_encoder() != 0) {
        std::cerr << "Failed to initialize MPP encoder" << std::endl;
        return -1;
    }
    
    std::cout << "Step 3: 分配帧缓冲区..." << std::endl;
    uint8_t* frame_buffer = new uint8_t[FRAME_BYTES];
    
    std::cout << "Step 4: 创建 MPP buffer..." << std::endl;
    MppBuffer frame_buf = NULL;
    MPP_RET ret = MPP_OK;
    size_t buffer_size = WIDTH * HEIGHT * 3 / 2;
    ret = mpp_buffer_get(NULL, &frame_buf, buffer_size);
    if (ret != MPP_OK || frame_buf == NULL) {
        fprintf(stderr, "创建MPP缓冲区失败: %d\n", ret);
        delete[] frame_buffer;
        return -1;
    }
    
    std::cout << "Step 5: 查找 HEVC 编码器..." << std::endl;
    AVFormatContext* output_ctx = nullptr;
    AVStream* stream = nullptr;
    AVCodecContext* codec_ctx = nullptr;
    
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_HEVC);
    if (!codec) {
        std::cerr << "找不到 HEVC 编码器" << std::endl;
        mpp_buffer_put(frame_buf);
        delete[] frame_buffer;
        return -1;
    }
    
    std::cout << "Step 6: 分配 codec context..." << std::endl;
    codec_ctx = avcodec_alloc_context3(codec);
    if (!codec_ctx) {
        std::cerr << "无法分配 codec context" << std::endl;
        mpp_buffer_put(frame_buf);
        delete[] frame_buffer;
        return -1;
    }
    
    std::cout << "Step 7: 配置 codec context..." << std::endl;
    codec_ctx->width = WIDTH;
    codec_ctx->height = HEIGHT;
    codec_ctx->pix_fmt = AV_PIX_FMT_YUV420P;
    // codec_ctx->pix_fmt=AV_PIX_FMT_NV12;
    codec_ctx->time_base = (AVRational){1, Video_Fps};
    codec_ctx->framerate = (AVRational){Video_Fps, 1};
    codec_ctx->bit_rate = 8000000;
    codec_ctx->gop_size = 10;
    codec_ctx->max_b_frames = 0;
    codec_ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;

    av_opt_set(codec_ctx->priv_data, "preset", "fast", 0);
    av_opt_set(codec_ctx->priv_data, "tune", "zerolatency", 0);
    av_opt_set(codec_ctx->priv_data, "profile", "main", 0);


    std::cout << "Step 8: 初始化 RTSP..." << std::endl;
    if (init_rtsp("udp://172.20.160.134:8000", output_ctx, stream, codec_ctx) < 0) {
        std::cerr << "RTSP初始化失败" << std::endl;
        avcodec_free_context(&codec_ctx);
        mpp_buffer_put(frame_buf);
        delete[] frame_buffer;
        return -1;
    }

    std::cout << "开始推流..." << std::endl;
    
    int64_t pts_counter = 0;
    int frame_count = 0;
    
    // 主循环
    while (true) {
        int px, py;
        bool has_coord;
        
        if (shm_access.get_aligned_data(frame_buffer, px, py, has_coord)) {
            frame_count++;
            
            if (has_coord) {
                std::cout << "Coordinates: (" << px << ", " << py << ")";
            }
            std::cout << std::endl;

            // 创建 OpenCV 图像
            cv::Mat img(IMG_HEIGHT, IMG_WIDTH, CV_8UC3, frame_buffer);

            if (has_coord) {
                // cv::circle(img, cv::Point(px, py), 5, cv::Scalar(0, 0, 255), -1);
                drawCrosshairAndCornerTicks(img, px, py); // 绘制跟踪框
            }
            
            // 编码并推流
            cv::imshow("Frame with Coordinates", img);
            if(cv::waitKey(1)=='q')
            {
                break;
            }
            if (encode_frame(img, output_ctx, stream, codec_ctx, frame_buf, pts_counter) < 0) {
                std::cerr << "推流失败" << std::endl;
                break;
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    
    // 清理资源
    std::cout << "清理资源..." << std::endl;
    
    if (output_ctx) {
        av_write_trailer(output_ctx);
        close_rtsp(output_ctx);
    }
    
    if (codec_ctx) {
        avcodec_free_context(&codec_ctx);
    }
    
    if (frame_buf) {
        mpp_buffer_put(frame_buf);
    }
    
    delete[] frame_buffer;
    
    // 清理 MPP 编码器
    if (mpp_cfg) {
        mpp_enc_cfg_deinit(mpp_cfg);
    }
    if (mpp_ctx) {
        mpp_destroy(mpp_ctx);
    }
    
    std::cout << "程序退出" << std::endl;
    return 0;
}











// #include <iostream>
// #include <thread>
// #include <chrono>
// #include <cstring>
// #include <sys/shm.h>
// #include <sys/sem.h>
// #include <errno.h>
// #include <opencv2/opencv.hpp>  // 引入 OpenCV

// #include "../include/common.h"

// // RK MPP 头文件
// #include <rockchip/rk_mpi.h>
// #include <rockchip/mpp_log.h>
// #include <rockchip/mpp_frame.h>
// #include <rockchip/mpp_packet.h>
// #include <rockchip/mpp_buffer.h>
// #include <rockchip/mpp_meta.h>
// // RGA 头文件
// #include <rga/im2d.h>
// #include <rga/RgaUtils.h>

// // ffmpeg
// extern "C" {
//     #include <libavcodec/avcodec.h>
//     #include <libavformat/avformat.h>
//     #include <libavdevice/avdevice.h>
//     #include <libavutil/opt.h>
//     #include <libavutil/imgutils.h>
//     #include <libswscale/swscale.h>
//     }

// #define WIDTH IMG_WIDTH   // 640
// #define HEIGHT IMG_HEIGHT // 512
// #define BITRATE 4000000
// // MPP相关变量
// MppCtx mpp_ctx = NULL;
// MppApi *mpp_mpi = NULL;
// MppEncCfg mpp_cfg = NULL;

// FILE *output_file = NULL;

// static volatile bool g_stop = false;
// void sigint_handler(int) { g_stop = true; }


// void bgr_to_nv12(const uint8_t* bgr_data, uint8_t* nv12_data, int width, int height) {
//     const int y_size = width * height;
//     uint8_t* y_plane  = nv12_data;
//     uint8_t* uv_plane = nv12_data + y_size;
//     const uint8_t* p = bgr_data;
//     for (int i = 0; i < height; ++i) {
//         uint8_t* y_row = y_plane + i * width;
//         for (int j = 0; j < width; ++j) {
//             y_row[j] = p[0]; 
//             p += 3;
//         }
//     }
//     std::memset(uv_plane, 128, y_size / 2);
// }
// // void bgr_to_nv12(const uint8_t* bgr_data, uint8_t* nv12_data, int width, int height) {
// //     const int y_size = width * height;
// //     uint8_t* y_plane  = nv12_data;
// //     uint8_t* uv_plane = nv12_data + y_size;
// //     const uint8_t* p = bgr_data;

// //     // 处理 Y 分量
// //     for (int i = 0; i < height; ++i) {
// //         uint8_t* y_row = y_plane + i * width;
// //         for (int j = 0; j < width; ++j) {
// //             y_row[j] = p[0];  // Y 分量是 BGR 中的蓝色分量
// //             p += 3;
// //         }
// //     }

// //     // 处理 UV 分量
// //     int uv_index = 0;
// //     for (int i = 0; i < height / 2; ++i) {  // 每两行处理一次 UV 数据
// //         for (int j = 0; j < width / 2; ++j) {
// //             // U 分量
// //             uv_plane[uv_index] = p[1];  // U 分量是 BGR 中的绿色分量
// //             // V 分量
// //             uv_plane[uv_index + 1] = p[2];  // V 分量是 BGR 中的红色分量
// //             p += 6;  // 每次跳过两个像素，处理每一对像素
// //             uv_index += 2;
// //         }
// //     }
// // }
// // 调用rga 做resize
// int rga_resize(const uint8_t* src_buf, uint8_t* dst_buf, 
//     int src_width, int src_height, int src_format,
//     int dst_width, int dst_height, int dst_format) {
// rga_buffer_t src_img, dst_img;
// rga_buffer_handle_t src_handle, dst_handle;
// int ret = 0;

// memset(&src_img, 0, sizeof(src_img));
// memset(&dst_img, 0, sizeof(dst_img));

// int src_buf_size = src_width * src_height * get_bpp_from_format(src_format);
// int dst_buf_size = dst_width * dst_height * get_bpp_from_format(dst_format);

// src_handle = importbuffer_virtualaddr((void*)src_buf, src_buf_size);
// dst_handle = importbuffer_virtualaddr(dst_buf, dst_buf_size);
// if (src_handle == 0 || dst_handle == 0) {
// printf("importbuffer failed!\n");
// return -1;
// }

// src_img = wrapbuffer_handle(src_handle, src_width, src_height, src_format);
// dst_img = wrapbuffer_handle(dst_handle, dst_width, dst_height, dst_format);

// ret = imcheck(src_img, dst_img, {}, {});
// if (IM_STATUS_NOERROR != ret) {
// printf("%d, check error! %s", __LINE__, imStrError((IM_STATUS)ret));
// return -1;
// }

// ret = imresize(src_img, dst_img);
// if (ret != IM_STATUS_SUCCESS) {
// printf("RGA resize failed, %s\n", imStrError((IM_STATUS)ret));
// return -1;
// }

// if (src_handle)
// releasebuffer_handle(src_handle);
// if (dst_handle)
// releasebuffer_handle(dst_handle);

// return 0;
// }
// //初始化 rtsp


// int init_rtsp(const std::string& rtsp_url, AVFormatContext*& output_ctx, AVStream*& stream, AVCodecContext*& codec_ctx) {
//     // 创建输出上下文
//     if (avformat_alloc_output_context2(&output_ctx, nullptr, "mpegts", rtsp_url.c_str()) < 0) {
//         std::cerr << "无法创建输出上下文" << std::endl;
//         return -1;
//     }

//     // 创建流
//     stream = avformat_new_stream(output_ctx, nullptr);
//     if (!stream) {
//         std::cerr << "无法创建流" << std::endl;
//         avformat_free_context(output_ctx);
//         return -1;
//     }
    
//     // 从 codec context 复制参数到流
//     if (avcodec_parameters_from_context(stream->codecpar, codec_ctx) < 0) {
//         std::cerr << "无法复制编码参数" << std::endl;
//         avformat_free_context(output_ctx);
//         return -1;
//     }
    
//     stream->time_base = codec_ctx->time_base;

//     // 打开输出
//     if (!(output_ctx->oformat->flags & AVFMT_NOFILE)) {
//         if (avio_open(&output_ctx->pb, output_ctx->url, AVIO_FLAG_WRITE) < 0) {
//             std::cerr << "无法打开输出URL: " << output_ctx->url << std::endl;
//             avformat_free_context(output_ctx);
//             return -1;
//         }
//     }

//     // 写入头部 - 不要传入编码器选项
//     if (avformat_write_header(output_ctx, nullptr) < 0) {
//         std::cerr << "无法写入输出头" << std::endl;
//         if (output_ctx->pb) {
//             avio_closep(&output_ctx->pb);
//         }
//         avformat_free_context(output_ctx);
//         return -1;
//     }

//     return 0;
// }

// // 关闭 RTSP 流
// void close_rtsp(AVFormatContext* output_ctx) {
//     if (output_ctx && !(output_ctx->oformat->flags & AVFMT_NOFILE)) {
//         avio_closep(&output_ctx->pb);
//     }
//     avformat_free_context(output_ctx);
// }



// int init_mpp_encoder() {
//     MPP_RET ret = MPP_OK;
//     ret = mpp_create(&mpp_ctx, &mpp_mpi);
//     if (ret != MPP_OK) {
//         fprintf(stderr, "创建MPP上下文失败: %d\n", ret);
//         return -1;
//     }
//     ret = mpp_init(mpp_ctx, MPP_CTX_ENC, MPP_VIDEO_CodingHEVC);
//     if (ret != MPP_OK) {
//         fprintf(stderr, "初始化MPP编码器失败: %d\n", ret);
//         mpp_destroy(mpp_ctx);
//         mpp_ctx = NULL;
//         return -1;
//     }
//     ret = mpp_enc_cfg_init(&mpp_cfg);
//     if (ret != MPP_OK) {
//         fprintf(stderr, "创建编码配置失败: %d\n", ret);
//         mpp_destroy(mpp_ctx);
//         mpp_ctx = NULL;
//         return -1;
//     }
//     mpp_enc_cfg_set_s32(mpp_cfg, "prep:width", WIDTH);
//     mpp_enc_cfg_set_s32(mpp_cfg, "prep:height", HEIGHT);
//     mpp_enc_cfg_set_s32(mpp_cfg, "prep:hor_stride", WIDTH);
//     mpp_enc_cfg_set_s32(mpp_cfg, "prep:ver_stride", HEIGHT);
//     mpp_enc_cfg_set_s32(mpp_cfg, "prep:format", MPP_FMT_YUV420SP);
//     // mpp_enc_cfg_set_s32(mpp_cfg, "prep:format", MPP_FMT_BUTT);
//     mpp_enc_cfg_set_s32(mpp_cfg, "rc:mode", MPP_ENC_RC_MODE_CBR);
//     mpp_enc_cfg_set_s32(mpp_cfg, "rc:bps_target", BITRATE);
//     mpp_enc_cfg_set_s32(mpp_cfg, "rc:bps_max", BITRATE * 3 / 2);
//     mpp_enc_cfg_set_s32(mpp_cfg, "rc:bps_min", BITRATE / 2);
//     mpp_enc_cfg_set_s32(mpp_cfg, "rc:fps_in_flex", 1);
//     mpp_enc_cfg_set_s32(mpp_cfg, "rc:fps_in_num", Video_Fps);
//     mpp_enc_cfg_set_s32(mpp_cfg, "rc:fps_in_denom", 1);
//     mpp_enc_cfg_set_s32(mpp_cfg, "rc:fps_out_flex", 0);
//     mpp_enc_cfg_set_s32(mpp_cfg, "rc:fps_out_num", Video_Fps);
//     mpp_enc_cfg_set_s32(mpp_cfg, "rc:fps_out_denom", 1);
//     mpp_enc_cfg_set_s32(mpp_cfg, "rc:gop", Video_Fps);
//     mpp_enc_cfg_set_s32(mpp_cfg, "rc:bframes", 0);
//     ret = mpp_mpi->control(mpp_ctx, MPP_ENC_SET_CFG, mpp_cfg);
//     if (ret != MPP_OK) {
//         fprintf(stderr, "应用编码配置失败: %d\n", ret);
//         mpp_enc_cfg_deinit(mpp_cfg);
//         mpp_cfg = NULL;
//         mpp_destroy(mpp_ctx);
//         mpp_ctx = NULL;
//         return -1;
//     }
//     return 0;
// }



// int encode_frame(cv::Mat& img, AVFormatContext* output_ctx, AVStream* stream,
//     AVCodecContext* codec_ctx, MppBuffer frame_buf, int64_t& pts_counter) {
// static uint8_t temp_buffer[FRAME_BYTES];

// // BGR 转 NV12 - 直接写入MPP缓冲区，减少一次内存拷贝
// void* buf_ptr = mpp_buffer_get_ptr(frame_buf);
// if (buf_ptr == nullptr) {
// std::cerr << "Failed to get buffer pointer" << std::endl;
// return -1;
// }

// bgr_to_nv12(img.data, (uint8_t*)buf_ptr, WIDTH, HEIGHT);

// // 初始化MPP帧
// MppFrame frame = NULL;
// MPP_RET ret = mpp_frame_init(&frame);
// if (ret != MPP_OK || frame == NULL) {
// std::cerr << "Failed to initialize MPP frame: " << ret << std::endl;
// return -1;
// }

// // 设置帧参数
// mpp_frame_set_width(frame, WIDTH);
// mpp_frame_set_height(frame, HEIGHT);
// mpp_frame_set_hor_stride(frame, WIDTH);
// mpp_frame_set_ver_stride(frame, HEIGHT);
// mpp_frame_set_fmt(frame, MPP_FMT_YUV420SP);
// mpp_frame_set_buffer(frame, frame_buf);
// mpp_frame_set_eos(frame, 0);

// // 发送帧到编码器
// ret = mpp_mpi->encode_put_frame(mpp_ctx, frame);
// if (ret != MPP_OK) {
// std::cerr << "Failed to put frame: " << ret << std::endl;
// mpp_frame_deinit(&frame);
// return -1;
// }

// mpp_frame_deinit(&frame);

// // 获取所有可用的编码包（支持异步编码）
// int packet_count = 0;
// while (packet_count < 5) { // 限制最多处理5个包，防止无限循环
// MppPacket packet = NULL;
// ret = mpp_mpi->encode_get_packet(mpp_ctx, &packet);

// if (ret != MPP_OK || !packet) {
// break;
// }

// size_t packet_len = mpp_packet_get_length(packet);
// void* packet_pos = mpp_packet_get_pos(packet);

// if (packet_len > 0 && packet_pos) {
// // 分配AVPacket
// AVPacket* pkt = av_packet_alloc();
// if (!pkt) {
//    std::cerr << "Failed to allocate AVPacket!" << std::endl;
//    mpp_packet_deinit(&packet);
//    return -1;
// }

// // 分配并拷贝数据
// uint8_t* data_copy = (uint8_t*)av_malloc(packet_len);
// if (!data_copy) {
//    av_packet_free(&pkt);
//    mpp_packet_deinit(&packet);
//    return -1;
// }

// memcpy(data_copy, packet_pos, packet_len);
// av_packet_from_data(pkt, data_copy, packet_len);

// // 设置包参数
// pkt->stream_index = stream->index;
// pkt->pts = pts_counter;
// pkt->dts = pts_counter;
// av_packet_rescale_ts(pkt, codec_ctx->time_base, stream->time_base);
// // 检查是否为关键帧（从MPP包获取，而不是手动标记）
// // if (mpp_packet_get_flag(packet) & MPP_PACKET_FLAG_INTRA) {
// //    pkt->flags |= AV_PKT_FLAG_KEY;
// // }

// pts_counter++;

// // 时间戳转换
// av_packet_rescale_ts(pkt, codec_ctx->time_base, stream->time_base);

// // 写入输出流
// int write_ret = av_interleaved_write_frame(output_ctx, pkt);
// if (write_ret < 0) {
//    char errbuf[128];
//    av_strerror(write_ret, errbuf, sizeof(errbuf));
//    std::cerr << "Failed to write packet: " << errbuf << std::endl;
// }

// av_packet_free(&pkt);
// packet_count++;
// }

// mpp_packet_deinit(&packet);
// }

// return 0;
// }


// // 共享内存访问类
// class SharedMemoryAccess {
// private:
//     int coord_shm_id;                // 坐标数据的共享内存 ID
//     struct SharedData* coord_data;   // 坐标数据指针
//     int sem_id;                      // 信号量 ID
    
//     int img_shm_fd;                  // 图像共享内存文件描述符
//     void* img_shm_ptr;               // 图像共享内存指针
//     size_t img_shm_size;             // 图像共享内存的大小
//     struct Control* control;         // 控制结构体指针
//     uint8_t* slots_base;             // 图像数据槽的基础指针
//     uint64_t last_consumed_pos;      // 上次消费的图像数据位置
    
// public:
//     // 构造函数，初始化成员变量
//     SharedMemoryAccess() : coord_shm_id(-1), coord_data(nullptr), sem_id(-1),
//                           img_shm_fd(-1), img_shm_ptr(nullptr), img_shm_size(0),
//                           control(nullptr), slots_base(nullptr), last_consumed_pos(0) {}

//     // 析构函数，释放资源
//     ~SharedMemoryAccess() {
//         cleanup();  // 清理共享内存和资源
//     }
    
//     // 初始化函数，初始化坐标共享内存和图像共享内存
//     bool init() {
//         return init_coord_shm() && init_image_shm();  // 返回初始化结果
//     }
    
//     // 清理函数，释放所有资源
//     void cleanup() {
//         if (coord_data) {
//             shmdt(coord_data);  // 断开坐标共享内存映射
//             coord_data = nullptr;
//         }
        
//         if (img_shm_ptr) {
//             close_shm(img_shm_ptr, img_shm_size, img_shm_fd);  // 关闭图像共享内存
//             img_shm_ptr = nullptr;
//             img_shm_fd = -1;
//         }
//     }
    
// private:
//     // 初始化坐标共享内存
//     bool init_coord_shm() {
//         coord_shm_id = shmget(SHM_KEY, sizeof(struct SharedData), 0666);  // 获取共享内存 ID
//         if (coord_shm_id == -1) {
//             perror("shmget failed for coordinate data");  // 如果失败，输出错误信息
//             return false;
//         }
        
//         coord_data = (struct SharedData*)shmat(coord_shm_id, nullptr, 0);  // 映射坐标数据到进程空间
//         if (coord_data == (struct SharedData*)-1) {
//             perror("shmat failed for coordinate data");  // 如果映射失败，输出错误信息
//             coord_data = nullptr;
//             return false;
//         }
        
//         sem_id = semget(SEM_KEY, 1, 0666);  // 获取信号量 ID
//         if (sem_id == -1) {
//             perror("semget failed");  // 如果获取失败，输出错误信息
//             return false;
//         }
        
//         return true;  // 初始化成功
//     }
    
//     // 初始化图像共享内存
//     bool init_image_shm() {
//         img_shm_size = total_shm_size_bytes();  // 获取图像共享内存的总大小
//         int is_creator;
        
//         img_shm_fd = shm_open_or_create(SHM_NAME, img_shm_size, &is_creator);  // 打开或创建图像共享内存
//         if (img_shm_fd < 0) {
//             std::cerr << "Failed to open image shared memory" << std::endl;  // 如果打开失败，输出错误信息
//             return false;
//         }
        
//         img_shm_ptr = mmap_shm(img_shm_fd, img_shm_size);  // 映射图像共享内存
//         if (!img_shm_ptr) {
//             close(img_shm_fd);  // 如果映射失败，关闭文件描述符
//             img_shm_fd = -1;
//             return false;
//         }
        
//         control = (struct Control*)img_shm_ptr;  // 获取控制结构体指针
//         slots_base = (uint8_t*)img_shm_ptr + sizeof(struct Control);  // 获取数据槽的基础指针
        
//         return true;  // 初始化成功
//     }
    
// public:
//     // 获取对齐的数据，返回图像帧及坐标
//     bool get_aligned_data(uint8_t* frame_buffer, int& px, int& py, bool& has_coord) {
//         has_coord = false;
//         int current_seq = coord_data->sequence_number;
//         for (int i = 0; i < RING_BUFFER_SIZE; ++i) {
//             uint8_t* slot_ptr = get_slot_ptr(slots_base, i, slot_size_bytes());
//             struct SlotHeader* header = reinterpret_cast<struct SlotHeader*>(slot_ptr);
//             uint32_t status = __atomic_load_n(&header->status, __ATOMIC_ACQUIRE);
//             uint64_t frame_id = __atomic_load_n(&header->frame_id, __ATOMIC_ACQUIRE);
//             // std::cout << "frame_id=" << frame_id << ", current_seq=" << current_seq << std::endl;
//             if (status == 2 && frame_id == current_seq) {
//                 uint8_t* frame_data = slot_ptr + sizeof(struct SlotHeader);  // 获取图像数据
//                 memcpy(frame_buffer, frame_data, FRAME_BYTES);  // 复制到帧缓冲区
//                 if (coord_data->updated) {
//                     px = coord_data->px;
//                     py = coord_data->py;
//                     has_coord = true;
//                 }
//                 return true;  // 找到匹配的图像帧，返回成功
//             }
//         }
//         return false;
//     }
//     // 打印当前状态
//     void print_status() {
//         if (control) {
//             uint64_t latest_pos = get_latest_frame_pos(control);  // 获取最新的帧位置
//             bool producer_active = is_producer_active(control);  // 获取生产者是否活动
            
//             std::cout << "Image ring buffer - Latest position: " << latest_pos 
//                       << ", Producer active: " << (producer_active ? "Yes" : "No") << std::endl;
//         }
        
//         if (coord_data) {
//             std::cout << "Coordinate data - Sequence: " << coord_data->sequence_number
//                       << ", Updated: " << (coord_data->updated ? "Yes" : "No")
//                       << ", Data: (" << coord_data->px << ", " << coord_data->py << ")" << std::endl;
//         }
//     }
// };

// int main() {
//     std::cout << "Step 1: 初始化共享内存..." << std::endl;
//     SharedMemoryAccess shm_access;
//     if (!shm_access.init()) {
//         std::cerr << "Failed to initialize shared memory access" << std::endl;
//         return -1;
//     }
    
//     std::cout << "Step 2: 初始化 MPP 编码器..." << std::endl;
//     if (init_mpp_encoder() != 0) {
//         std::cerr << "Failed to initialize MPP encoder" << std::endl;
//         return -1;
//     }
    
//     std::cout << "Step 3: 分配帧缓冲区..." << std::endl;
//     uint8_t* frame_buffer = new uint8_t[FRAME_BYTES];
    
//     std::cout << "Step 4: 创建 MPP buffer..." << std::endl;
//     MppBuffer frame_buf = NULL;
//     MPP_RET ret = MPP_OK;
//     size_t buffer_size = WIDTH * HEIGHT * 3 / 2;
//     ret = mpp_buffer_get(NULL, &frame_buf, buffer_size);
//     if (ret != MPP_OK || frame_buf == NULL) {
//         fprintf(stderr, "创建MPP缓冲区失败: %d\n", ret);
//         delete[] frame_buffer;
//         return -1;
//     }
    
//     std::cout << "Step 5: 查找 HEVC 编码器..." << std::endl;
//     AVFormatContext* output_ctx = nullptr;
//     AVStream* stream = nullptr;
//     AVCodecContext* codec_ctx = nullptr;
    
//     const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_HEVC);
//     if (!codec) {
//         std::cerr << "找不到 HEVC 编码器" << std::endl;
//         mpp_buffer_put(frame_buf);
//         delete[] frame_buffer;
//         return -1;
//     }
    
//     std::cout << "Step 6: 分配 codec context..." << std::endl;
//     codec_ctx = avcodec_alloc_context3(codec);
//     if (!codec_ctx) {
//         std::cerr << "无法分配 codec context" << std::endl;
//         mpp_buffer_put(frame_buf);
//         delete[] frame_buffer;
//         return -1;
//     }
    
//     std::cout << "Step 7: 配置 codec context..." << std::endl;
//     codec_ctx->width = WIDTH;
//     codec_ctx->height = HEIGHT;
//     codec_ctx->pix_fmt = AV_PIX_FMT_YUV420P;
//     // codec_ctx->pix_fmt=AV_PIX_FMT_NV12;
//     codec_ctx->time_base = (AVRational){1, Video_Fps};
//     codec_ctx->framerate = (AVRational){Video_Fps, 1};
//     codec_ctx->bit_rate = 8000000;
//     codec_ctx->gop_size = 10;
//     codec_ctx->max_b_frames = 0;
//     codec_ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;

//     av_opt_set(codec_ctx->priv_data, "preset", "fast", 0);
//     av_opt_set(codec_ctx->priv_data, "tune", "zerolatency", 0);
//     av_opt_set(codec_ctx->priv_data, "profile", "main", 0);


//     std::cout << "Step 8: 初始化 RTSP..." << std::endl;
//     if (init_rtsp("udp://192.168.1.134:8000", output_ctx, stream, codec_ctx) < 0) {
//         std::cerr << "RTSP初始化失败" << std::endl;
//         avcodec_free_context(&codec_ctx);
//         mpp_buffer_put(frame_buf);
//         delete[] frame_buffer;
//         return -1;
//     }

//     std::cout << "开始推流..." << std::endl;
    
//     int64_t pts_counter = 0;
//     int frame_count = 0;
    
//     // 主循环
//     while (true) {
//         int px, py;
//         bool has_coord;
        
//         if (shm_access.get_aligned_data(frame_buffer, px, py, has_coord)) {
//             frame_count++;
            
//             // if (frame_count % 30 == 0) {  // 每30帧打印一次
//             //     std::cout << "已处理 " << frame_count << " 帧";
//             if (has_coord) {
//                 std::cout << "Coordinates: (" << px << ", " << py << ")";
//             }
//             std::cout << std::endl;
//             // }

//             // 创建 OpenCV 图像
//             cv::Mat img(IMG_HEIGHT, IMG_WIDTH, CV_8UC3, frame_buffer);

//             if (has_coord) {
//                 cv::circle(img, cv::Point(px, py), 5, cv::Scalar(0, 0, 255), -1);
//             }
            
//             // 编码并推流
//             cv::imshow("Frame with Coordinates", img);
//             if(cv::waitKey(1)=='q')
//             {
//                 break;
//             }
//             if (encode_frame(img, output_ctx, stream, codec_ctx, frame_buf, pts_counter) < 0) {
//                 std::cerr << "推流失败" << std::endl;
//                 break;
//             }
//         } else {
//             std::this_thread::sleep_for(std::chrono::milliseconds(10));
//         }
        
//         // 每1000次循环打印一次状态
//         static int status_counter = 0;
//         if (++status_counter % 1000 == 0) {
//             shm_access.print_status();
//         }
//     }
    
//     // 清理资源
//     std::cout << "清理资源..." << std::endl;
    
//     if (output_ctx) {
//         av_write_trailer(output_ctx);
//         close_rtsp(output_ctx);
//     }
    
//     if (codec_ctx) {
//         avcodec_free_context(&codec_ctx);
//     }
    
//     if (frame_buf) {
//         mpp_buffer_put(frame_buf);
//     }
    
//     delete[] frame_buffer;
    
//     // 清理 MPP 编码器
//     if (mpp_cfg) {
//         mpp_enc_cfg_deinit(mpp_cfg);
//     }
//     if (mpp_ctx) {
//         mpp_destroy(mpp_ctx);
//     }
    
//     std::cout << "程序退出" << std::endl;
//     return 0;
// }