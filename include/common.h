#ifndef COMMON_H
#define COMMON_H

#include <sys/shm.h>
#include <sys/sem.h>
#include <unistd.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>        /* 用于文件模式常量 */
#include <fcntl.h>           /* 用于 O_* 常量 */
#include <unistd.h>
#include <stdio.h>
#include <errno.h>
#include <sys/time.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IMG_WIDTH 640 
// #define IMG_HEIGHT 512 
#define IMG_HEIGHT 480 
#define Horizontal_Angle 12.5 
#define Vertical_Angle 10.0
#define Video_Fps 30

// 坐标数据共享内存
#define SHM_KEY 1234  // 坐标数据共享内存的键值
#define SEM_KEY 5678  // 信号量的键值

// 坐标数据结构
struct SharedData {
    int px; // x 坐标
    int py; // y 坐标
    int updated; // 坐标数据是否已更新
    int sequence_number;  // 序列号，递增，用来判断是否更新
    float h_fov;           // 水平视场角
    float v_fov;           // 垂直视场角
    uint16_t h_res;        // 水平分辨率
    uint16_t v_res;        // 垂直分辨率
};

// 图像数据帧与坐标数据帧，通过 sequence_number 与 frame_id 进行对齐操作。
// 红外图像数据共享内存
#define SHM_NAME "/img_shm_lowoverhead"  // 图像共享内存的名称
#define IMG_CHANNEL 3  // 图像的通道数（例如 RGB）
#define RING_BUFFER_SIZE 8  // 环形缓冲区大小

#define FRAME_BYTES (IMG_WIDTH * IMG_HEIGHT * IMG_CHANNEL)  // 每一帧图像的数据大小（字节数）

// 控制块结构体，用于环形缓冲区的多消费者模型
struct Control {
    uint32_t capacity;              // 环形缓冲区的容量 (RING_BUFFER_SIZE)
    uint32_t frame_bytes;           // 每帧图像的字节数 (FRAME_BYTES)
    volatile uint64_t write_pos;    // 生产者写入的位置（单调递增）
    volatile uint64_t latest_pos;   // 最新的已完成帧的位置
    uint64_t total_produced;        // 总共生成的帧数
    uint64_t last_heartbeat_us;     // 生产者的最后心跳时间戳（微秒）
    uint8_t pad[16];                // 对齐填充
} __attribute__((aligned(64)));

// 每个环形缓冲区槽的头部结构体
struct SlotHeader {
    volatile uint64_t frame_id;     // 帧的序列号
    volatile uint64_t timestamp_us; // 帧的时间戳（微秒）
    volatile uint32_t status;       // 0=空, 1=写入中, 2=已准备好
    uint32_t reserved;              // 填充
} __attribute__((aligned(32)));

// 辅助函数
// 获取当前时间的微秒级时间戳
static inline uint64_t now_us(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);  // 获取当前时间
    return (uint64_t)(tv.tv_sec) * 1000000ULL + (uint64_t)(tv.tv_usec);  // 转换为微秒
}

// 计算单个槽的字节大小（槽头部 + 图像数据）
static inline size_t slot_size_bytes(void) {
    return sizeof(struct SlotHeader) + FRAME_BYTES;  // 返回槽的大小
}

// 计算共享内存的总字节大小（控制块 + 所有槽的大小）
static inline size_t total_shm_size_bytes(void) {
    return sizeof(struct Control) + RING_BUFFER_SIZE * slot_size_bytes();  // 返回总内存大小
}

// 打开或创建共享内存，返回文件描述符，并设置 is_creator 标志（如果创建了新的共享内存，则为 1）
static inline int shm_open_or_create(const char* name, size_t size, int *is_creator) {
    // 尝试创建共享内存（O_CREAT | O_EXCL 来检测创建新内存）
    int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0666);
    if (fd >= 0) {
        *is_creator = 1;  // 如果创建了新的共享内存，则设置 is_creator 为 1
        if (ftruncate(fd, (off_t)size) != 0) {  // 设置共享内存大小
            perror("ftruncate");
            close(fd);
            shm_unlink(name);  // 出现错误时删除共享内存
            return -1;
        }
        return fd;
    } else {
        if (errno == EEXIST) {  // 如果共享内存已存在，打开它
            fd = shm_open(name, O_RDWR, 0666);
            if (fd < 0) {
                perror("shm_open existing");
                return -1;
            }
            *is_creator = 0;  // 如果共享内存已存在，设置 is_creator 为 0
            return fd;
        } else {
            perror("shm_open");
            return -1;
        }
    }
}

// 将共享内存文件描述符映射到进程的地址空间
static inline void* mmap_shm(int fd, size_t size) {
    void* p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);  // 映射内存
    if (p == MAP_FAILED) {
        perror("mmap");
        return NULL;
    }
    return p;
}

// 解除映射并关闭共享内存
static inline void close_shm(void* ptr, size_t size, int fd) {
    if (ptr && ptr != MAP_FAILED) munmap(ptr, size);  // 解除内存映射
    if (fd >= 0) close(fd);  // 关闭文件描述符
}

// 使用 GCC 内置函数进行原子操作的包装
// 加载共享控制变量的 uint32_t 类型值，使用指定的内存顺序（memorder）
static inline uint32_t atomic_load_u32(volatile uint32_t* addr, int memorder) {
    return __atomic_load_n((uint32_t*)addr, memorder);  // 原子加载操作
}

// 存储 uint32_t 类型值到共享内存，使用指定的内存顺序（memorder）
static inline void atomic_store_u32(volatile uint32_t* addr, uint32_t val, int memorder) {
    __atomic_store_n((uint32_t*)addr, val, memorder);  // 原子存储操作
}

// 检查生产者是否活跃（通过心跳检查）
static inline bool is_producer_active(struct Control* ctrl) {
    uint64_t current_time = now_us();  // 获取当前时间
    uint64_t last_heartbeat = __atomic_load_n(&ctrl->last_heartbeat_us, __ATOMIC_ACQUIRE);  // 获取生产者的最后心跳时间
    return (current_time - last_heartbeat) < 2000000ULL;  // 判断是否在 2 秒内有心跳
}

// 环形缓冲区帮助函数
// 计算环形缓冲区槽的索引（通过位置）
static inline uint32_t ring_slot_index(uint64_t pos) { // 取模实现 0~(RING_BUFFER_SIZE-1)的循环 
    return (uint32_t)(pos & (RING_BUFFER_SIZE - 1));  // 对 RING_BUFFER_SIZE 取模（快速计算） RING_BUFFER_SIZE == 2 ^ n
}

// 根据位置获取槽的指针
static inline uint8_t* get_slot_ptr(uint8_t* slots_base, uint64_t pos, size_t slot_bytes) {
    return slots_base + ring_slot_index(pos) * slot_bytes;  // 获取指定位置的槽指针
}

// 检查槽是否可用于写入（不被慢消费者读取）
static inline bool is_slot_available_for_write(struct SlotHeader* sh, uint64_t write_pos, uint64_t latest_pos) {
    // 如果写入位置和最新位置之间的差距超过缓冲区的一半，或者槽的状态不是写入中，则可以写入
    return (write_pos - latest_pos) < (RING_BUFFER_SIZE / 2) || 
           __atomic_load_n(&sh->status, __ATOMIC_ACQUIRE) != 1; // 不是正在写入状态
}

// 获取最新帧的位置（原子加载）
static inline uint64_t get_latest_frame_pos(struct Control* ctrl) {
    return __atomic_load_n(&ctrl->latest_pos, __ATOMIC_ACQUIRE);  // 原子加载最新帧位置
}

#ifdef __cplusplus
}
#endif

#endif // COMMON_H
