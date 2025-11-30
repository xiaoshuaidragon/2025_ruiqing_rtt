#include <iostream>
#include <string>
#include <fstream>
#include <time.h>
#include <sys/time.h>
#include <sys/stat.h>  // 新增头文件
#include <cstring>    // 用于 strlen
#include <unistd.h>   // 用于 usleep
#include <thread>  // 包含 std::this_thread 和 sleep_for
#include <chrono>  // 包含 std::chrono 和 milliseconds
#include <signal.h>

// opencv
#include "opencv2/core/core.hpp"
#include "opencv2/highgui/highgui.hpp"
#include "opencv2/imgproc/imgproc.hpp"

// fdsst
#include "fdssttracker.hpp"

// share memory
#include "../include/common.h"

static volatile bool g_stop = false;
void sigint_handler(int) { g_stop = true; }
cv::Rect2d roi;
bool selectBox = false; // 用于判断是否选择了框
cv::Point center;
std::vector<cv::Point2d> points;

void onMouse(int event, int x, int y, int flags, void* userdata) {
    if (event == cv::EVENT_LBUTTONDOWN) {
        roi.x = x;
        roi.y = y;
        selectBox = true;
    } else if (event == cv::EVENT_MOUSEMOVE && selectBox) {
        roi.width = x - roi.x;
        roi.height = y - roi.y;
    } else if (event == cv::EVENT_LBUTTONUP) {
        selectBox = false;
        if (roi.width < 0) {
            roi.x += roi.width;
            roi.width = -roi.width;
        }
        if (roi.height < 0) {
            roi.y += roi.height;
            roi.height = -roi.height;
        }
    }
}

int main(int argc, char *argv[])
{
    signal(SIGINT, sigint_handler);
    /* 读取摄像头数据 */
    // cv::VideoCapture cap("/dev/video21", cv::CAP_V4L2); /* BGR */
    cv::VideoCapture cap("./data/feiji.mp4", cv::CAP_ANY);
    if (!cap.isOpened()) {
        std::cerr << "Error: Unable to open video source" << std::endl;
        return -1;
    }
    double fps = cap.get(cv::CAP_PROP_FPS);
    std::cout << "Frame rate: " << fps << " FPS" << std::endl;
    cv::namedWindow("tracking");

    // share memory
    // 坐标数据的共享内存
    int shm_id = shmget(SHM_KEY, sizeof(SharedData), IPC_CREAT | 0666);
    if (shm_id == -1) {
        perror("shmget failed");
        return 1;
    }
    SharedData* shared_data = (SharedData*)shmat(shm_id, nullptr, 0);
    if (shared_data == (SharedData*)-1) {
        perror("shmat failed");
        return 1;
    }
    int sem_id = semget(SEM_KEY, 1, IPC_CREAT | 0666);
    if (sem_id == -1) {
        perror("semget failed");
        return 1;
    }
    semctl(sem_id, 0, SETVAL, 1);
    shared_data -> sequence_number = 0;
    shared_data -> updated = 0;
    std::cout << "Producer started. Press Ctrl+C to stop." << std::endl;

    // 设置鼠标回调函数
    cv::setMouseCallback("tracking", onMouse, nullptr);
	/* fdsst */
	bool HOG = true;
	bool FIXEDWINDOW = false;
	bool MULTISCALE = true;
	bool SILENT = true;
	bool LAB = false;
	FDSSTTracker tracker(HOG, FIXEDWINDOW, MULTISCALE, LAB);
	bool track_result;
	float track_threshold = 0.5f;
	cv::Mat frame, dst, frame_clone; // frame: bgr dst: gray
	bool initialized = false; // 是否初始化了跟踪器
    float ax = 0.0, ay = 0.0;
    int frame_id = 0;
	while(!g_stop)
	{
		cap.read(frame);
		if (frame.empty())
		{
			std::cerr << "Error: Empty frame." << std::endl;
			break;
		}

        // 图像处理
        cv::cvtColor(frame, dst, cv::COLOR_BGR2GRAY);
        if (selectBox) {
            cv::rectangle(frame, roi, cv::Scalar(0, 255, 0), 2);
        }
        if (!initialized && !selectBox && roi.area() > 0) {
            if (roi.x >= 0 && roi.y >= 0 && roi.x + roi.width <= frame.cols && roi.y + roi.height <= frame.rows) {
                tracker.init(roi, dst);  // 初始化跟踪器
                initialized = true;
            } else {
                std::cerr << "Error: The selected ROI is outside the image bounds!" << std::endl;
            }
        }
        struct sembuf sem_op;
        sem_op.sem_num = 0;
        sem_op.sem_op = -1;
        sem_op.sem_flg = 0;
        if (semop(sem_id, &sem_op, 1) == -1) { // sem_op.sem_op = -1 lock ;sem_op.sem_op = 1 unlock
            perror("semop lock failed");
            continue;
        }
        // 如果已初始化跟踪器，则进行跟踪
        if (initialized) {
            roi = tracker.update(dst, track_result, track_threshold); // 更新跟踪
            if (track_result) {
                cv::rectangle(frame, roi, cv::Scalar(255, 255, 0), 2);
				center.x = roi.x + roi.width / 2;
				center.y = roi.y + roi.height / 2;
				cv::circle(frame, center, 3, cv::Scalar(0, 255, 0), -1);
                shared_data -> px = center.x;
                shared_data -> py = center.y;
                shared_data -> updated = 1;
            } else {
                shared_data -> px = int(IMG_WIDTH / 2);
                shared_data -> py = int(IMG_HEIGHT / 2);
                shared_data -> updated = 0;
                std::cerr << "Tracking failure!" << std::endl;
            }
            shared_data -> sequence_number = frame_id;
        }
        sem_op.sem_op = 1;
        if (semop(sem_id, &sem_op, 1) == -1) { // unlock
            perror("semop unlock failed");
        }
		imshow("tracking", frame);

        if (cv::waitKey(1) == 'q') {
            break;
        }
        frame_id++;
	}

    cap.release();
    cv::destroyAllWindows();
    shmdt(shared_data);
	return 0;
}