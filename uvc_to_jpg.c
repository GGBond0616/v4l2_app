/*
 * 文件名：uvc_to_jpg.c
 * 日期：2025-02-26
 *
 * 文件功能：
 *     使用 Linux V4L2 接口采集 USB 摄像头的视频数据，
 *     将摄像头输出的 MJPEG 图像保存为 JPG 图片。
 *
 * 实现方法：
 *     1. open() 打开摄像头设备
 *     2. ioctl() 配置和控制摄像头
 *     3. mmap() 将驱动缓冲区映射到用户空间
 *     4. poll() 等待摄像头产生图像
 *     5. write() 将图像数据保存到文件
 *     6. close() 关闭设备
 *
 * 原作者提供的编译方式：
 *     sudo gcc -o uvc_to_jpg uvc_to_jpg.c
 *
 * 原作者提供的运行方式：
 *     sudo ./uvc_to_jpg /dev/videoX
 */

/* ==================== 头文件 ==================== */

#include <sys/types.h>          // Linux 系统数据类型
#include <sys/stat.h>           // 文件状态、文件权限相关定义
#include <fcntl.h>              // open()、O_RDWR、O_CREAT
#include <sys/ioctl.h>          // ioctl() 设备控制函数
#include <unistd.h>             // write()、close() 等系统调用
#include <stdio.h>              // printf()、fprintf()、sprintf()、perror()
#include <stdlib.h>             // C 标准工具库
#include <string.h>             // memset() 等字符串和内存操作函数
#include <linux/types.h>        // Linux 内核接口使用的数据类型
#include <linux/videodev2.h>    // V4L2 核心头文件，包含结构体和控制命令
#include <poll.h>               // poll()、struct pollfd
#include <sys/mman.h>           // mmap()、munmap()、MAP_SHARED
#include <jpeglib.h>            // JPEG 编解码库，本程序实际上没有使用其函数
#include <linux/fb.h>           // Framebuffer 显示相关定义，本程序暂未使用
#include <errno.h>  // errno 错误码，用于检查数字转换是否异常

/* ==================== 宏定义 ==================== */

// 请求摄像头采集图像的宽度
#define FRAME_SIZE_X    640

// 请求摄像头采集图像的高度
#define FRAME_SIZE_Y    480
/*
 * 功能：将字符串转换为指定范围内的正整数
 * str：需要转换的字符串
 * max：允许的最大值
 * result：保存转换结果的变量地址
 * 返回值：0 成功，-1 失败
 */
static int parse_int(const char *str, int max, int *result)
{
    char *end;
    errno = 0;

    long value = strtol(str, &end, 10);

    if (errno != 0 || end == str ||
        *end != '\0' || value < 1 || value > max)
    {
        return -1;
    }

    *result = (int)value;

    return 0;
}

/*
 * 功能：将 JPEG 图像数据保存到文件
 *
 * filename：图片文件名称
 * data：图像数据的起始地址
 * len：图像数据的有效长度
 *
 * 返回值：0 成功，-1 失败
 */
static int save_jpeg(const char *filename,
                     const void *data, size_t len)
{
    // 将通用指针转换为字节指针，方便移动地址
    const unsigned char *p = data;

    // 创建文件，如果文件已存在，则清空原内容
    int fd_file = open(filename,
                       O_WRONLY | O_CREAT | O_TRUNC,
                       0666);

    if (fd_file < 0)
        return -1;

    // 循环写入，直到所有图像数据写入完成
    while (len > 0)
    {
        ssize_t n = write(fd_file, p, len);

        if (n < 0)
        {
            // 如果写入操作被信号中断，则重新尝试
            if (errno == EINTR)
                continue;

            // 保存错误码，避免被 close() 影响
            int saved_errno = errno;

            close(fd_file);
            errno = saved_errno;
            return -1;
        }

        // 防止没有写入任何数据时出现死循环
        if (n == 0)
        {
            close(fd_file);
            errno = EIO;
            return -1;
        }

        // 移动指针，指向尚未写入的数据
        p += n;

        // 更新剩余需要写入的字节数
        len -= (size_t)n;
    }

    // 关闭文件，并返回关闭结果
    return close(fd_file);
}

/* ==================== 主函数 ==================== */

int main(int argc, char **argv)
{
    // 用于保存函数返回值，但当前代码中没有使用
    // 因此 GCC 会提示 unused variable 警告
    int ret;

    // 摄像头设备的文件描述符
    // 后续通过 fd 操作 /dev/video0 等设备
    int fd;

    // V4L2 图像格式描述结构体
    // 用于枚举摄像头支持的图像格式，例如 MJPEG、YUYV
    struct v4l2_fmtdesc fmtdesc;

    // V4L2 图像尺寸枚举结构体
    // 用于查询某种图像格式支持哪些分辨率
    struct v4l2_frmsizeenum fsenum;

    // 指针数组，用于保存 mmap() 返回的缓冲区地址
    // 每个元素指向一块摄像头图像缓冲区
    // 最多可以保存 32 个缓冲区地址
    void *bufs[32];

    // 图像格式的枚举索引
    int fmt_index = 0;

    // 图像分辨率的枚举索引
    int frame_index = 0;

    // 保存驱动实际分配的缓冲区数量
    int buf_cnt;

    // 通用循环变量
    int i;

    // 指定 V4L2 设备的缓冲区类型
    // VIDEO_CAPTURE 表示单平面视频采集设备
    // 与显示输出设备 VIDEO_OUTPUT 相区别
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

    // poll() 使用的文件描述符数组
    // 因为只监听一个摄像头，所以数组长度为 1
    struct pollfd fds[1];

    // 用于保存生成的 JPG 图片文件名
    char filename[32];

    // 图片编号计数器，从 0 开始递增
    // 例如：
    // video_raw_data_0000.jpg
    // video_raw_data_0001.jpg
    int file_cnt = 0;
    int capture_count = 10;

    int width = FRAME_SIZE_X;    // 默认宽度
    int height = FRAME_SIZE_Y;   // 默认高度

    /* ==================== 检查命令行参数 ==================== */

    /*
     * argc：命令行参数数量
     * argv：命令行参数字符串数组
     *
     * 例如执行：
     *     ./uvc_to_jpg /dev/video0
     *
     * argc    = 2
     * argv[0] = "./uvc_to_jpg"
     * argv[1] = "/dev/video0"
     */

        /* 检查命令行参数数量 */
    if (argc != 2 && argc != 3 && argc != 5)
    {
        printf("Usage: %s </dev/videoX> [count] [width height]\n",
            argv[0]);
        return -1;
    }

    /* 解析采集数量 */
    if (argc >= 3)
    {
        if (parse_int(argv[2], 1000, &capture_count) != 0)
        {
            printf("Invalid capture count\n");
            return -1;
        }
    }

    /* 解析图像分辨率 */
    if (argc == 5)
    {
        if (parse_int(argv[3], 4096, &width) != 0 ||
            parse_int(argv[4], 4096, &height) != 0)
        {
            printf("Invalid resolution\n");
            return -1;
        }
    }

    /* 打印本次采集参数 */
    printf("Capture count: %d\n", capture_count);
    printf("Requested resolution: %d x %d\n", width, height);

    // 检查摄像头设备路径指针是否为空
    // 当前 argc 检查通过后，这个判断通常是多余的
    if (argv[1] == NULL)
        goto _err;


    /* ==================== 1. 打开摄像头设备 ==================== */

    /*
     * Linux 中摄像头通常表现为设备文件：
     *
     *     /dev/video0
     *     /dev/video1
     *
     * 使用 open() 打开设备，得到文件描述符 fd。
     *
     * O_RDWR：以可读可写方式打开设备。
     * 后续需要对摄像头进行配置、缓冲区管理和内存映射。
     */

    fd = open(argv[1], O_RDWR);

    // open() 失败返回 -1
    if (fd < 0)
    {
        printf("can not open %s\n", argv[1]);

        // 跳转到错误处理位置
        goto _err;
    }


    /* ==================== 2. 查询摄像头设备能力 ==================== */

    /*
     * 不同的 /dev/videoX 设备可能支持不同的功能。
     *
     * 因此打开设备后，首先需要查询：
     *
     * 1. 是否支持视频采集
     * 2. 是否支持流式 I/O
     *
     * 使用 VIDIOC_QUERYCAP 命令完成查询。
     */

    // 定义设备能力结构体
    struct v4l2_capability cap;

    // 将结构体所有字节清零，避免未初始化数据
    memset(&cap, 0, sizeof(struct v4l2_capability));

    /*
     * ioctl()：Linux 设备控制接口
     *
     * 参数1：fd，摄像头文件描述符
     * 参数2：VIDIOC_QUERYCAP，查询设备能力的控制命令
     * 参数3：&cap，结构体地址，用于接收驱动返回的信息
     *
     * 驱动会将查询到的设备信息填写到 cap 中。
     */

    if (0 == ioctl(fd, VIDIOC_QUERYCAP, &cap))
    {
        /*
         * cap.capabilities 是一个位掩码。
         * 不同的二进制位表示不同的设备能力。
         *
         * 使用按位与 & 判断某项能力是否存在。
         *
         * 注意：
         * 更严谨的程序还应在 V4L2_CAP_DEVICE_CAPS
         * 被设置时检查 cap.device_caps。
         */

        // 判断设备是否支持单平面视频采集
        if ((cap.capabilities & V4L2_CAP_VIDEO_CAPTURE) == 0)
        {
            fprintf(stderr,
                    "Error opening device %s: video capture not supported.\n",
                    argv[1]);

            goto _ioc_querycap_err;
        }

        /*
         * 判断设备是否支持 Streaming I/O。
         *
         * 本程序后面使用 MMAP 缓冲区进行流式采集，
         * 因此设备必须支持该能力。
         */

        if (!(cap.capabilities & V4L2_CAP_STREAMING))
        {
            fprintf(stderr,
                    "%s does not support streaming i/o\n",
                    argv[1]);

            goto _ioc_querycap_err;
        }
    }
    else
    {
        // 查询设备能力失败
        printf("can not get capability\n");

        goto _ioc_querycap_err;
    }


    /* ==================== 3. 枚举摄像头支持的图像格式 ==================== */

    /*
     * 摄像头可能支持多种图像格式，例如：
     *
     * MJPEG：经过 JPEG 压缩的图像
     * YUYV ：未压缩的 YUV422 图像
     *
     * 每种图像格式又可能支持多种分辨率。
     *
     * 例如：
     * MJPEG
     *     640 x 480
     *     1280 x 720
     *
     * YUYV
     *     320 x 240
     *     640 x 480
     *
     * 因此这里使用两层 while 循环：
     *
     * 外层：枚举图像格式
     * 内层：枚举该格式支持的分辨率
     */

    while (1)
    {
        // 指定当前要查询的格式索引
        fmtdesc.index = fmt_index;

        // 指定查询视频采集设备的图像格式
        fmtdesc.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

        /*
         * VIDIOC_ENUM_FMT：枚举摄像头支持的图像格式。
         *
         * index 从 0 开始递增。
         *
         * 如果查询成功，驱动将结果填写到 fmtdesc 中。
         * 当索引超出支持的格式数量时，通常返回错误，
         * 程序通过 break 退出枚举循环。
         *
         * 注意：更规范的写法应先将 fmtdesc 清零。
         */

        if (0 != ioctl(fd, VIDIOC_ENUM_FMT, &fmtdesc))
            break;

        // 每切换一种图像格式，都需要重新从第 0 个分辨率开始查询
        frame_index = 0;

        /*
         * description：图像格式的描述字符串
         * pixelformat：图像格式的 FourCC 编码
         *
         * FourCC 使用四个字符表示一种像素格式，
         * 例如 MJPG、YUYV。
         *
         * 原代码使用整数形式打印 pixelformat。
         */

        printf("format %s,%d:\n",
               fmtdesc.description,
               fmtdesc.pixelformat);


        /* 枚举当前图像格式支持的分辨率 */

        while (1)
        {
            // 清零图像尺寸枚举结构体
            memset(&fsenum, 0, sizeof(struct v4l2_frmsizeenum));

            // 指定要查询哪一种图像格式的分辨率
            fsenum.pixel_format = fmtdesc.pixelformat;

            // 指定当前分辨率索引
            fsenum.index = frame_index;

            /*
             * VIDIOC_ENUM_FRAMESIZES：
             * 查询指定图像格式支持的分辨率。
             *
             * 如果查询成功，驱动将结果填写到 fsenum 中。
             */

            if (ioctl(fd, VIDIOC_ENUM_FRAMESIZES, &fsenum) == 0)
            {
                /*
                 * discrete.width ：图像宽度
                 * discrete.height：图像高度
                 *
                 * discrete 表示离散分辨率，
                 * 即摄像头支持若干固定尺寸。
                 *
                 * 注意：
                 * 原代码默认分辨率类型为离散类型，
                 * 没有处理连续或步进分辨率。
                 */

                printf("\t%d: %d x %d\n",
                       frame_index,
                       fsenum.discrete.width,
                       fsenum.discrete.height);
            }
            else
            {
                // 当前格式的分辨率枚举结束
                // 或者查询过程中发生错误
                break;
            }

            // 查询下一个分辨率
            frame_index++;
        }

        // 查询下一种图像格式
        fmt_index++;
    }


    /* ==================== 4. 设置摄像头图像格式 ==================== */

    /*
     * 前面只是查询摄像头支持哪些格式和分辨率，
     * 并没有真正设置摄像头的采集参数。
     *
     * 这里使用 VIDIOC_S_FMT 设置：
     *
     * 图像宽度：640
     * 图像高度：480
     * 图像格式：MJPEG
     */

    // V4L2 图像格式配置结构体
    struct v4l2_format fmt;

    // 清零结构体
    memset(&fmt, 0, sizeof(struct v4l2_format));

    // 指定设备类型为单平面视频采集
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

    fmt.fmt.pix.width = width;
    fmt.fmt.pix.height = height;

    /*
     * 设置像素格式为 MJPEG。
     *
     * MJPEG 的每帧图像采用 JPEG 压缩编码。
     *
     * 因此摄像头输出完整 JPEG 帧时，
     * 可以直接将每帧的数据写入 JPG 文件，
     * 不需要在本程序中再次进行 JPEG 压缩。
     */

    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_MJPEG;

    /*
     * field：视频场类型。
     *
     * V4L2_FIELD_ANY 表示应用程序不限定具体场类型，
     * 由驱动选择合适的类型。
     */

    fmt.fmt.pix.field = V4L2_FIELD_ANY;

    /*
     * VIDIOC_S_FMT：设置摄像头采集格式。
     *
     * 注意：
     * 请求 640x480，不一定就能得到 640x480。
     * 驱动可能根据硬件能力调整分辨率和像素格式。
     *
     * ioctl() 返回后，fmt 中保存的是实际协商结果。
     */

    if (0 == ioctl(fd, VIDIOC_S_FMT, &fmt))
    {
        // 打印驱动实际设置成功的分辨率
        printf("the final frame-size has been set : %d x %d\n",
               fmt.fmt.pix.width,
               fmt.fmt.pix.height);

        // 后续优化：
        // 应检查 fmt.fmt.pix.pixelformat 是否仍然为 MJPEG
    }
    else
    {
        printf("can not set format\n");

        goto _ioc_sfmt_err;
    }


    /* ==================== 5. 申请摄像头缓冲区 ==================== */

    /*
     * 摄像头采集的视频数据需要存放在内存中。
     *
     * V4L2 支持通过 VIDIOC_REQBUFS 向驱动申请缓冲区。
     *
     * 本程序使用 MMAP 方式：
     *
     * 1. 驱动负责分配和管理视频缓冲区
     * 2. 用户程序通过 mmap() 映射这些缓冲区
     * 3. 摄像头采集完成后，用户程序直接读取映射的数据
     *
     * 这样不需要使用 read() 将每帧数据额外复制到
     * 应用程序自己分配的接收缓冲区。
     */

    // 缓冲区申请结构体
    struct v4l2_requestbuffers rb;

    // 清零结构体
    memset(&rb, 0, sizeof(struct v4l2_requestbuffers));

    // 请求驱动分配 32 个缓冲区
    rb.count = 32;

    // 指定缓冲区用于视频采集
    rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

    /*
     * 指定缓冲区的内存使用方式。
     *
     * V4L2_MEMORY_MMAP：
     *     驱动分配缓冲区，用户空间通过 mmap() 访问。
     *
     * V4L2_MEMORY_USERPTR：
     *     应用程序提供自己分配的缓冲区。
     *
     * V4L2_MEMORY_DMABUF：
     *     通过 DMA-BUF 文件描述符共享缓冲区。
     *
     * 当前程序采用比较常见的 MMAP 方式。
     */

    rb.memory = V4L2_MEMORY_MMAP;

    /*
     * VIDIOC_REQBUFS：
     * 请求驱动分配视频采集缓冲区。
     *
     * rb.count 在调用前表示请求数量，
     * 调用后表示驱动实际分配的数量。
     */

    if (0 == ioctl(fd, VIDIOC_REQBUFS, &rb))
    {
        // 保存实际申请到的缓冲区数量
        buf_cnt = rb.count;

        /*
         * 遍历所有申请成功的缓冲区。
         *
         * 每个缓冲区都需要：
         *     1. 查询缓冲区信息
         *     2. 将缓冲区映射到用户空间
         *
         * 注意：
         * rb.count 是无符号整数，而 i 是 int，
         * 所以这里会产生 signed/unsigned 比较警告。
         *
         * 更严谨的代码还需要检查 rb.count 是否为 0，
         * 以及是否超过 bufs 数组容量。
         */

        for (i = 0; i < rb.count; i++)
        {
            // V4L2 单个缓冲区的描述结构体
            struct v4l2_buffer buf;

            // 清零结构体
            memset(&buf, 0, sizeof(struct v4l2_buffer));

            // 指定当前查询第几个缓冲区
            buf.index = i;

            // 指定视频采集缓冲区类型
            buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

            // 指定 MMAP 内存映射方式
            buf.memory = V4L2_MEMORY_MMAP;

            /*
             * VIDIOC_QUERYBUF：
             * 查询指定缓冲区的信息。
             *
             * 驱动会返回：
             *
             * buf.length：
             *     缓冲区的映射长度。
             *
             * buf.m.offset：
             *     用于 mmap() 的设备内存映射偏移量。
             *
             * buf.index：
             *     缓冲区编号。
             */

            if (0 == ioctl(fd, VIDIOC_QUERYBUF, &buf))
            {
                /*
                 * mmap()：内存映射函数。
                 *
                 * 将驱动管理的摄像头缓冲区映射到
                 * 当前进程的虚拟地址空间。
                 *
                 * 参数1：0
                 *     由操作系统选择映射的虚拟地址。
                 *
                 * 参数2：buf.length
                 *     需要映射的内存长度。
                 *
                 * 参数3：PROT_READ | PROT_WRITE
                 *     映射区域允许读取和写入。
                 *
                 * 参数4：MAP_SHARED
                 *     使用共享映射。
                 *
                 * 参数5：fd
                 *     摄像头设备文件描述符。
                 *
                 * 参数6：buf.m.offset
                 *     由驱动提供的映射偏移量。
                 *
                 * 返回值：
                 *     成功：映射区域的起始虚拟地址。
                 *     失败：MAP_FAILED。
                 *
                 * 注意：
                 * mmap() 不是直接返回物理内存地址。
                 */

                bufs[i] = mmap(0,
                               buf.length,
                               PROT_READ | PROT_WRITE,
                               MAP_SHARED,
                               fd,
                               buf.m.offset);

                /*
                 * bufs[] 保存每个缓冲区对应的虚拟地址。
                 *
                 * 例如：
                 * bufs[0]：第 0 个缓冲区的地址
                 * bufs[1]：第 1 个缓冲区的地址
                 * bufs[2]：第 2 个缓冲区的地址
                 *
                 * 后面获取图像时，通过 buf.index
                 * 就能找到当前图像所在的内存。
                 */

                if (bufs[i] == MAP_FAILED)
                {
                    printf("Unable to map buffer");

                    goto _err;
                }

                // 后续优化：
                // 应额外保存每个缓冲区的 buf.length，
                // 方便退出时使用 munmap() 解除映射。
            }
            else
            {
                printf("can not query buffer\n");

                goto _err;
            }
        }
    }
    else
    {
        printf("can not request buffers\n");

        goto _ioc_reqbufs_err;
    }


    /* ==================== 6. 将缓冲区加入驱动队列 ==================== */

    /*
     * 前面只是完成缓冲区的申请和映射。
     *
     * 摄像头驱动还需要知道哪些缓冲区可以用于采集。
     *
     * 使用 VIDIOC_QBUF 将缓冲区交给驱动。
     *
     * QBUF：Queue Buffer，缓冲区入队。
     *
     * 入队之后，缓冲区由驱动控制，
     * 驱动可以将新采集的图像写入其中。
     *
     * 此时应用程序不应该随意访问这些缓冲区。
     */

    for (i = 0; i < buf_cnt; ++i)
    {
        // 定义缓冲区描述结构体
        struct v4l2_buffer buf;

        // 清零结构体
        memset(&buf, 0, sizeof(struct v4l2_buffer));

        // 指定要入队的缓冲区编号
        buf.index = i;

        // 指定视频采集类型
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

        // 指定 MMAP 方式
        buf.memory = V4L2_MEMORY_MMAP;

        /*
         * 将当前缓冲区交给摄像头驱动。
         *
         * 假设驱动分配了 4 个缓冲区，
         * 那么循环会依次将 0、1、2、3 号缓冲区入队。
         */

        if (0 != ioctl(fd, VIDIOC_QBUF, &buf))
        {
            // perror() 会根据 errno 输出具体的错误信息
            perror("Unable to queue buffer");

            goto _ioc_qbuf_err;
        }
    }


    /* ==================== 7. 启动摄像头采集 ==================== */

    /*
     * 前面已经完成摄像头的所有基本准备工作：
     *
     * 1. 打开设备
     * 2. 查询设备能力
     * 3. 设置图像格式
     * 4. 申请缓冲区
     * 5. 映射缓冲区
     * 6. 缓冲区入队
     *
     * 现在使用 VIDIOC_STREAMON 正式启动视频采集。
     *
     * 驱动开始接收摄像头产生的数据，
     * 并将图像填充到已经入队的缓冲区中。
     */

    if (0 != ioctl(fd, VIDIOC_STREAMON, &type))
    {
        printf("Unable to start capture\n");

        goto _err;
    }

    printf("\nstart camera ...\n");


    /* ==================== 8. 循环采集图像 ==================== */

    /*
     * 这是整个程序最核心的业务处理部分。
     *
     * 每次循环完成：
     *
     * 1. poll() 等待一帧图像准备完成
     * 2. VIDIOC_DQBUF 获取已经填充的缓冲区
     * 3. write() 保存图像为 JPG 文件
     * 4. VIDIOC_QBUF 将缓冲区重新交给驱动
     *
     * 如此不断循环，实现连续采集。
     *
     * 当前 while (1) 表示无限循环。
     *
     * 后续如果需要采集 10 张图片后退出，
     * 可以将这里修改为 while (file_cnt < 10)。
     */

    while (file_cnt < capture_count)
    {
        /* ---------- 8.1 等待摄像头数据 ---------- */

        // 清零 pollfd 数组
        memset(fds, 0, sizeof(fds));

        // 设置需要监听的文件描述符
        fds[0].fd = fd;

        /*
         * events：希望监听的事件。
         *
         * POLLIN 表示监听可读事件。
         * 对于当前 V4L2 采集设备，通常表示有图像缓冲区
         * 已经准备完成，可以尝试进行出队操作。
         */

        fds[0].events = POLLIN;

        /*
         * poll()：等待文件描述符发生指定事件。
         *
         * 参数1：fds
         *     需要监听的文件描述符数组。
         *
         * 参数2：1
         *     数组中的文件描述符数量。
         *
         * 参数3：-1
         *     无限期等待，直到发生事件或出现错误。
         *
         * 返回值：
         *     > 0：发生事件的文件描述符数量
         *     = 0：等待超时
         *     < 0：发生错误
         *
         * 因为这里只有一个文件描述符，
         * 所以返回 1 表示该文件描述符发生了事件。
         *
         * 注意：
         * 返回 1 不一定代表正常的 POLLIN 事件，
         * 更严谨的程序应检查 fds[0].revents。
         */

        if (1 == poll(fds, 1, -1))
        {
            /* ---------- 8.2 获取已采集完成的缓冲区 ---------- */

            // 定义缓冲区结构体
            struct v4l2_buffer buf;

            // 清零结构体
            memset(&buf, 0, sizeof(struct v4l2_buffer));

            // 指定视频采集缓冲区
            buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

            // 指定 MMAP 方式
            buf.memory = V4L2_MEMORY_MMAP;

            /*
             * VIDIOC_DQBUF：
             * Dequeue Buffer，缓冲区出队。
             *
             * 从驱动中取出一个已经采集完成的缓冲区。
             *
             * 驱动会将相关信息填写到 buf 中。
             *
             * 重点成员：
             *
             * buf.index：
             *     当前采集完成的缓冲区编号。
             *
             * buf.bytesused：
             *     当前帧实际使用的有效数据字节数。
             *
             * buf.length：
             *     缓冲区的容量。
             *
             * buf.timestamp：
             *     图像帧的时间戳。
             *
             * buf.sequence：
             *     视频帧的序列编号。
             *
             * 出队成功后，应用程序获得该缓冲区的使用权，
             * 可以读取其中的图像数据。
             */

            if (0 != ioctl(fd, VIDIOC_DQBUF, &buf))
            {
                printf("Unable to dequeue buffer\n");

                goto _ioc_dqbuf_err;
            }


            /* ---------- 8.3 将图像保存为 JPG 文件 ---------- */

            /*
             * 摄像头在前面被设置为 MJPEG 格式。
             *
             * 因此当前缓冲区中预期保存的是一帧
             * JPEG 压缩图像数据。
             *
             * 如果该帧包含完整有效的 JPEG 数据，
             * 直接保存到 .jpg 文件即可。
             *
             * 不需要将其解码为 RGB，
             * 也不需要再次进行 JPEG 编码。
             */


            /*
             * sprintf()：格式化字符串。
             *
             * %04d 表示以十进制整数形式输出，
             * 最少占 4 个字符，不足时在前面补 0。
             *
             * file_cnt++ 是后置自增运算：
             * 先使用当前值生成文件名，再将计数器加 1。
             *
             * 例如：
             *
             * file_cnt = 0：
             *     video_raw_data_0000.jpg
             *
             * file_cnt = 1：
             *     video_raw_data_0001.jpg
             *
             * 注意：
             * 当前是在保存文件之前就增加了计数器，
             * 所以 file_cnt 不能严格代表成功保存的图片数。
             *
             * 后续还可以使用 snprintf() 限制输出长度。
             */
            /* 生成图片文件名 */
            snprintf(filename, sizeof(filename),
                    "video_raw_data_%04d.jpg", file_cnt);

            /* 保存 JPEG 图片 */
            if (save_jpeg(filename,
                        bufs[buf.index],
                        buf.bytesused) != 0)
            {
                perror("save_jpeg");
                goto _err;
            }

            /* 保存成功后，计数器才增加 */
            file_cnt++;

            printf("capture to %s\n", filename);

            /* ---------- 8.4 将缓冲区重新归还给驱动 ---------- */

            /*
             * 当前图像已经处理完毕。
             *
             * 之前通过 VIDIOC_DQBUF 获得了该缓冲区，
             * 现在需要使用 VIDIOC_QBUF 将其归还给驱动。
             *
             * 驱动就可以使用这块缓冲区保存后续图像。
             *
             * 这个过程非常重要：
             *
             * 如果一直 DQBUF，而不执行 QBUF，
             * 驱动可用的缓冲区会逐渐耗尽，
             * 最终无法继续正常采集。
             *
             * 另外，QBUF 成功之后，
             * 应用程序就不应该继续读取该缓冲区中的旧图像，
             * 因为驱动可能随时覆盖其中的数据。
             */

            if (0 != ioctl(fd, VIDIOC_QBUF, &buf))
            {
                printf("Unable to queue buffer");

                goto _ioc_qbuf_err;
            }
        }
    }


    /* ==================== 9. 停止摄像头采集 ==================== */

    /*
     * VIDIOC_STREAMOFF：
     * 停止视频流采集。
     *
     * 驱动停止向视频缓冲区填充图像，
     * 并结束当前流式采集过程。
     *
     * 注意：
     * 当前采集循环是 while (1)，没有正常退出条件。
     * 因此原程序正常运行时无法执行到这里。
     *
     * 后续我们修改循环条件后，
     * 就可以正常退出循环并停止摄像头。
     */

    if (0 != ioctl(fd, VIDIOC_STREAMOFF, &type))
    {
        printf("Unable to stop capture\n");

        goto _ioc_streamoff_err;
    }


    /* ==================== 10. 释放资源 ==================== */

    /*
     * 关闭摄像头文件描述符。
     *
     * 注意：
     * 前面调用了 mmap()，
     * 正常情况下应该先对每个映射区域调用 munmap()，
     * 再关闭摄像头文件描述符。
     *
     * 原代码没有显式解除内存映射，
     * 这是我们后面需要完善的地方。
     */

    close(fd);

    // 程序正常结束
    return 0;


    /* ==================== 错误处理 ==================== */

    /*
     * 以下是 goto 使用的错误处理标签。
     *
     * 当程序某个阶段发生错误时，
     * 可以跳转到相应的标签位置。
     *
     * 使用 goto 进行集中式资源清理，
     * 是 Linux C 语言工程中常见的设计方法。
     *
     * 但当前作者只是定义了多个错误标签，
     * 最终统一执行 return -1。
     *
     * 并没有根据错误发生的阶段，
     * 释放已经申请成功的资源。
     *
     * 后续应该根据实际情况完成：
     *
     * 1. 停止视频流
     * 2. munmap() 解除内存映射
     * 3. close() 关闭摄像头设备
     *
     * 避免资源清理逻辑不完整。
     */

_ioc_qbuf_err:         // 缓冲区入队失败
_ioc_reqbufs_err:      // 申请缓冲区失败
_ioc_sfmt_err:         // 设置图像格式失败
_ioc_querycap_err:     // 查询设备能力失败
_ioc_streamoff_err:    // 停止视频流失败
_ioc_dqbuf_err:        // 缓冲区出队失败
_err:                 // 通用错误处理入口

    // 返回失败，通知程序调用者
    return -1;
}