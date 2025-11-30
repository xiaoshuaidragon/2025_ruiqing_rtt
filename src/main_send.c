#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdbool.h>
#include <stddef.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdint.h>
#include <pthread.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <linux/rpmsg.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/sem.h>
#include <time.h>

#include "../include/common.h"

/****************************************************
 *    你原本 RPMsg Demo 中的函数（保持不动）
 ****************************************************/
#define RPMSG_MASTER_ADDR (0x1005)
#define RPMSG_REMOTE_ADDR (0x4004)

static char* file_deref_link(char *fpath, char *link_name)
{
    char path[512] = {0};
    char rel_path[256] = {0};

    int n = snprintf(path, 256, "%s/%s", fpath, link_name);
    if (n < 0 || n >= 256) return NULL;

    int nr = readlink(path, rel_path, sizeof(rel_path));
    if (nr < 0) return NULL;

    memset(path, 0, sizeof(path));
    sprintf(path, "%s/%s", fpath, rel_path);

    return realpath(path, NULL);
}

static int file_read_string(char *fpath, char *buf, int size)
{
    int fd = open(fpath, O_RDONLY);
    if (fd < 0) return -errno;

    int bytes = read(fd, buf, size);
    close(fd);

    if (bytes <= 0) return -EIO;
    buf[bytes - 1] = '\0';
    return bytes;
}

static int file_read_value(char *fpath)
{
    char buf[32];
    int ret = file_read_string(fpath, buf, sizeof(buf));
    if (ret < 0) return ret;
    return strtol(buf, NULL, 0);
}

static int rpmsg_char_get_local_endpt(void)
{
    char fpath[512] = {0};
    char rpmsg[16];
    sprintf(rpmsg, "rpmsg%u", 0);

    char *rpath = file_deref_link("/sys/class/rpmsg", rpmsg);
    if (!rpath) return -ENOENT;

    sprintf(fpath, "%s/src", rpath);
    free(rpath);

    return file_read_value(fpath);
}

static int rpmsg_char_destroy_eptdev(int fd)
{
    int ret = ioctl(fd, RPMSG_DESTROY_EPT_IOCTL, NULL);
    close(fd);
    return ret;
}

/****************************************************
 *            定义发送数据结构
 ****************************************************/
typedef struct
{
    uint8_t valid;   // 1=有效,2=无目标
    float dx;
    float dy;
} __attribute__((packed)) MsgData;

/****************************************************
 *              偏移角计算
 ****************************************************/
void Calculate_off_target_distance(int pix, int piy,
                                   float* px, float* py,
                                   int Hpix, int Vpix,
                                   double Ax, double Ay)
{
    *px = (pix - Hpix * 0.5) * Ax / Hpix;
    *py = (Vpix * 0.5 - piy) * Ay / Vpix;
}

/****************************************************
 *               timespec 加法
 ****************************************************/
static inline void timespec_add_ns(struct timespec* t, long long ns)
{
    t->tv_nsec += ns;
    while (t->tv_nsec >= 1000000000LL) {
        t->tv_nsec -= 1000000000LL;
        t->tv_sec++;
    }
}

/****************************************************
 *               主程序入口
 ****************************************************/
static volatile int running = 1;
static void on_sig(int sig) { running = 0; }

int main()
{
    /***************************************************
     * 1. 绑核 + 实时化设置
     ***************************************************/
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    mlockall(MCL_CURRENT | MCL_FUTURE);

    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(7, &set);              // 默认绑到 CPU7
    sched_setaffinity(0, sizeof(set), &set);

    struct sched_param sp = {.sched_priority = 80};
    sched_setscheduler(0, SCHED_FIFO, &sp);

    /***************************************************
     * 2. 打开共享内存 + 信号量
     ***************************************************/
    int shm_id = shmget(SHM_KEY, sizeof(struct SharedData), 0666);
    if (shm_id < 0) { perror("shmget"); return -1; }

    struct SharedData* shm =
        (struct SharedData*)shmat(shm_id, NULL, 0);

    if (shm == (void*)-1) { perror("shmat"); return -1; }

    int sem_id = semget(SEM_KEY, 1, 0666);
    if (sem_id < 0) { perror("semget"); return -1; }

    /***************************************************
     * 3. 创建 RPMsg endpoint
     ***************************************************/
    int local_addr = rpmsg_char_get_local_endpt();
    if (local_addr < 0)
    {
        printf("ERROR: get rpmsg local endpoint failed\n");
        return -1;
    }

    struct rpmsg_endpoint_info eptinfo;
    strcpy(eptinfo.name, "rpmsg-send");
    eptinfo.src = local_addr;
    eptinfo.dst = RPMSG_REMOTE_ADDR;

    int ept_fd = open("/dev/rpmsg_ctrl0", O_RDWR);
    if (ept_fd < 0) { perror("open rpmsg_ctrl"); return -1; }

    int ch_fd = ioctl(ept_fd, RPMSG_CREATE_EPT_IOCTL, &eptinfo);
    if (ch_fd < 0)
    {
        perror("CREATE EPT");
        close(ept_fd);
        return -1;
    }

    /***************************************************
     * 4. 进入 20ms 循环
     ***************************************************/
    const long long PERIOD = 20LL * 1000 * 1000;

    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    timespec_add_ns(&next, PERIOD);

    int last_seq = -1;

    printf("RPMsg sender running...\n");

    while (running)
    {
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);

        /*********** 共享内存 互斥锁 ***********/
        struct sembuf op = {0, -1, 0};
        semop(sem_id, &op, 1);

        int px = shm->px;
        int py = shm->py;

        float h_fov = shm->h_fov;
        float v_fov = shm->v_fov;
        int   hres = shm->h_res;
        int   vres = shm->v_res;

        MsgData msg;
        float dx, dy;

        if (shm->updated && shm->sequence_number != last_seq)
        {
            msg.valid = 1;
            Calculate_off_target_distance(px, py, &dx, &dy,
                                          hres, vres,
                                          h_fov, v_fov);

            msg.dx = dx;
            msg.dy = dy;
            last_seq = shm->sequence_number;
        }
        else
        {
            msg.valid = 2;
            msg.dx = 0;
            msg.dy = 0;
        }

        shm->updated = 0;

        /******** 解锁 ********/
        op.sem_op = +1;
        semop(sem_id, &op, 1);

        /*********** 通过 RPMsg 发送 ***********/
        write(ch_fd, &msg, sizeof(msg));

        /*********** 下一周期 ***********/
        timespec_add_ns(&next, PERIOD);
    }

    printf("Stopping...\n");
    rpmsg_char_destroy_eptdev(ch_fd);
    close(ept_fd);
    return 0;
}