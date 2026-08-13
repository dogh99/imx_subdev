#include <linux/module.h>
#include <linux/i2c.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/regulator/consumer.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/of_device.h>
#include <linux/of.h>
#include <media/media-entity.h>
#include <media/v4l2-common.h>
#include <media/v4l2-subdev.h>
#include <media/v4l2-async.h>
#include <media/v4l2-ctrls.h>
#include <linux/rk-camera-module.h>
#include <linux/pm_runtime.h>

#define IMX415_REG_END 0xffff
#define IMX415_XVCLK_FREQ 37125000 //外部输入时钟频率
#define IMX415_REG_INCKSEL4          0x311a
#define IMX415_INCKSEL4_RESET_VALUE  0xe0
#define IMX415_REG_MODE_SELECT  0x3000

#define IMX415_MODE_STANDBY     0x01
#define IMX415_MODE_STREAMING   0x00

#define IMX415_NUM_DATA_LANES    4   //四条数据lane
#define IMX415_BITS_PER_SAMPLE   10     //每个像素10bit RAW10
#define IMX415_LINK_FREQ         446000000LL  //表示MIPI DPHY的链路频率
#define IMX415_NAME "imx415"

//曝光控制部分
#define IMX415_SHR0_REG_L    0x3050
#define IMX415_SHR0_REG_M    0x3051
#define IMX415_SHR0_REG_H    0x3052

#define IMX415_GAIN_REG_L        0x3090
#define IMX415_GAIN_REG_H        0x3091

#define IMX415_EXPOSURE_MIN      4
#define IMX415_EXPOSURE_STEP     1

#define IMX415_GAIN_MIN          0x00
#define IMX415_GAIN_MAX          0xf0
#define IMX415_GAIN_STEP         1
#define IMX415_GAIN_DEFAULT      0x40

#define IMX415_VTS_REG_L        0x3024
#define IMX415_VTS_REG_M        0x3025
#define IMX415_VTS_REG_H        0x3026
#define IMX415_VTS_MAX          0x7fff


//尺寸裁剪
#define IMX415_CROP_WIDTH       3840
#define IMX415_CROP_HEIGHT      2160
#define IMX415_CROP_START(src, dst) \
    ((((src) - (dst)) / 2 / 4) * 4)



//定义每秒可以传输多少个像素
#define IMX415_PIXEL_RATE        \
    (IMX415_LINK_FREQ * 2 * IMX415_NUM_DATA_LANES /    \
    IMX415_BITS_PER_SAMPLE)
//对于 MIPI D-PHY，数据在时钟的上升沿和下降沿都会传输，也就是 DDR，因此要乘2


static const s64 imx415_link_freq_menu[] = {
    IMX415_LINK_FREQ,
};

struct my_imx415{
    struct device* device;
    struct i2c_client* client;

    //V4l2 subdev
    struct v4l2_subdev sd;
    struct media_pad pad; //负责描述每个模块有什么输入与输出

    struct v4l2_ctrl_handler ctrl_handler;  //控制项
    struct v4l2_ctrl *link_freq;          //链路频率
    struct v4l2_ctrl *pixel_rate;         //像素速率
    struct v4l2_ctrl *exposure;           //曝光时间   单位为行时间
    struct v4l2_ctrl *anal_gain;          //模拟增益
    struct v4l2_ctrl *hblank;             //横向消隐时间 单位为像素时钟个数
    struct v4l2_ctrl *vblank;             //纵向消隐时间 单位为行时间  

    u32 cur_vts;   //当前的VTS,即一帧的总行数   vts = 有效像素(纵向分辨率) + vblank(纵向消隐)


    //硬件资源
    struct clk* xvclk;   //外部输入时钟
    struct gpio_desc* reset_gpio; //imx415硬件复位
    struct gpio_desc* power_gpio;
    
    const struct imx415_mode* curr_mode;
    bool streaming;  //记录开流状态用

    struct mutex mutex;

    u32 module_index;
    const char *module_facing;
    const char *module_name;
    const char *lens_name;

};

struct imx415_reg {    //寄存器表中的一项
    u16 address;
    u8 value;
};





static void imx415_get_module_info(struct my_imx415* imx415, struct rkmodule_inf* inf)
//给应用层的外部接口
{
    memset(inf, 0, sizeof(*inf));

    strlcpy(inf->base.sensor,
            IMX415_NAME,
            sizeof(inf->base.sensor));

    strlcpy(inf->base.module,
            imx415->module_name,
            sizeof(inf->base.module));

    strlcpy(inf->base.lens,
            imx415->lens_name,
            sizeof(inf->base.lens));
}


static long imx415_ioctl(struct v4l2_subdev* sd, unsigned int cmd, void* arg)
//arg是用户传递的参数,可以是地址,可以是一个要设置的参数
{
    struct my_imx415* imx415 = container_of(sd, struct my_imx415, sd);

    switch(cmd){
        case RKMODULE_GET_MODULE_INFO:
            imx415_get_module_info(imx415, (struct rkmodule_inf *)arg);
            return 0;

        default:
            return -ENOIOCTLCMD;
    }
}

static const struct v4l2_subdev_core_ops imx415_core_ops = {
    .ioctl = imx415_ioctl,
};



/*
真实寄存器表可以这样表达：
static const struct imx415_reg imx415_test_regs[] = {
    { 0x3000, 0x01 },
    { 0x3002, 0x01 },
    { IMX415_REG_END, 0x00 },
};
*/

static __maybe_unused const struct imx415_reg imx415_global_10bit_3864x2192_regs[] = {
	{0x3002, 0x00},
	{0x3008, 0x7F},
	{0x300A, 0x5B},
	{0x3031, 0x00},
	{0x3032, 0x00},
	{0x30C1, 0x00},
	{0x30D9, 0x06},
	{0x3116, 0x24},
	{0x311E, 0x24},
	{0x32D4, 0x21},
	{0x32EC, 0xA1},
	{0x3452, 0x7F},
	{0x3453, 0x03},
	{0x358A, 0x04},
	{0x35A1, 0x02},
	{0x36BC, 0x0C},
	{0x36CC, 0x53},
	{0x36CD, 0x00},
	{0x36CE, 0x3C},
	{0x36D0, 0x8C},
	{0x36D1, 0x00},
	{0x36D2, 0x71},
	{0x36D4, 0x3C},
	{0x36D6, 0x53},
	{0x36D7, 0x00},
	{0x36D8, 0x71},
	{0x36DA, 0x8C},
	{0x36DB, 0x00},
	{0x3701, 0x00},
	{0x3724, 0x02},
	{0x3726, 0x02},
	{0x3732, 0x02},
	{0x3734, 0x03},
	{0x3736, 0x03},
	{0x3742, 0x03},
	{0x3862, 0xE0},
	{0x38CC, 0x30},
	{0x38CD, 0x2F},
	{0x395C, 0x0C},
	{0x3A42, 0xD1},
	{0x3A4C, 0x77},
	{0x3AE0, 0x02},
	{0x3AEC, 0x0C},
	{0x3B00, 0x2E},
	{0x3B06, 0x29},
	{0x3B98, 0x25},
	{0x3B99, 0x21},
	{0x3B9B, 0x13},
	{0x3B9C, 0x13},
	{0x3B9D, 0x13},
	{0x3B9E, 0x13},
	{0x3BA1, 0x00},
	{0x3BA2, 0x06},
	{0x3BA3, 0x0B},
	{0x3BA4, 0x10},
	{0x3BA5, 0x14},
	{0x3BA6, 0x18},
	{0x3BA7, 0x1A},
	{0x3BA8, 0x1A},
	{0x3BA9, 0x1A},
	{0x3BAC, 0xED},
	{0x3BAD, 0x01},
	{0x3BAE, 0xF6},
	{0x3BAF, 0x02},
	{0x3BB0, 0xA2},
	{0x3BB1, 0x03},
	{0x3BB2, 0xE0},
	{0x3BB3, 0x03},
	{0x3BB4, 0xE0},
	{0x3BB5, 0x03},
	{0x3BB6, 0xE0},
	{0x3BB7, 0x03},
	{0x3BB8, 0xE0},
	{0x3BBA, 0xE0},
	{0x3BBC, 0xDA},
	{0x3BBE, 0x88},
	{0x3BC0, 0x44},
	{0x3BC2, 0x7B},
	{0x3BC4, 0xA2},
	{0x3BC8, 0xBD},
	{0x3BCA, 0xBD},
	{0x4004, 0x48},
	{0x4005, 0x09},
	{IMX415_REG_END, 0x00},
};


static __maybe_unused const struct imx415_reg imx415_linear_10bit_3864x2192_891M_regs[] = {
	{0x3020, 0x00},
	{0x3021, 0x00},
	{0x3022, 0x00},
	{0x3024, 0xCA},
	{0x3025, 0x08},
	{0x3028, 0x4C}, //HMAX的低8位
	{0x3029, 0x04},  //HMAX的高8位
	{0x302C, 0x00},
	{0x302D, 0x00},
	{0x3033, 0x05},
	{0x3050, 0x08},
	{0x3051, 0x00},
	{0x3054, 0x19},
	{0x3058, 0x3E},
	{0x3060, 0x25},
	{0x3064, 0x4a},
	{0x30CF, 0x00},
	{0x3118, 0xC0},
	{0x3260, 0x01},
	{0x400C, 0x00},
	{0x4018, 0x7F},
	{0x401A, 0x37},
	{0x401C, 0x37},
	{0x401E, 0xF7},
	{0x401F, 0x00},
	{0x4020, 0x3F},
	{0x4022, 0x6F},
	{0x4024, 0x3F},
	{0x4026, 0x5F},
	{0x4028, 0x2F},
	{0x4074, 0x01},
	{IMX415_REG_END, 0x00},
};


//模式结构体
struct imx415_mode {
    u32 width; //图像尺寸
    u32 height;
    u32 bus_fmt; //media bus格式

    struct v4l2_fract max_fps;   //最大帧率

    u32 hts_def;   //一行总共占用的像素时钟周期数
    u32 vts_def;   //一帧总共占用的行周期数

    const struct imx415_reg* global_reg_list; //所有模式共用的初始化寄存器
    const struct imx415_reg* reg_list;  //该模式对应的寄存器表

};

//对图像进行居中裁剪,裁剪到目标尺寸3840x2160
static int imx415_get_selection(
    struct v4l2_subdev* sd,
    struct v4l2_subdev_pad_config *cfg,
    struct v4l2_subdev_selection *sel
)
{
    struct my_imx415* imx415 = container_of(sd, struct my_imx415, sd);
    const struct imx415_mode *mode = imx415->curr_mode;

    if (sel->pad != 0)
        return -EINVAL;

    if (sel->target != V4L2_SEL_TGT_CROP_BOUNDS)
        return -EINVAL;

    sel->r.left =
        IMX415_CROP_START(mode->width, IMX415_CROP_WIDTH);
    sel->r.top =
        IMX415_CROP_START(mode->height, IMX415_CROP_HEIGHT);
    sel->r.width = IMX415_CROP_WIDTH;
    sel->r.height = IMX415_CROP_HEIGHT;

    return 0;
}

//定义一个模式
struct imx415_mode imx415_modes[] = {
    {
        .width = 3864,
        .height = 2192,

        /*
         * Bayer顺序后面还需要结合实际画面确认。
         * 先沿用Rockchip BSP模式。
         */
        .bus_fmt = MEDIA_BUS_FMT_SGBRG10_1X10, //pad之间传输的数据格式

        .max_fps = {
            .numerator = 10000,
            .denominator = 300000,
        },

     
        .hts_def =  0x044c * IMX415_NUM_DATA_LANES  * 2,  // 8800 HMAX x 4条lane x DDR双沿2  HMAX描述的是一行有多少个sensor内部时钟周期 hts_def描述的是一行有多少个像素时间    
        //HTS = HMAX × PIXEL_RATE / HMAX_CLOCK
        .vts_def = 0x08ca,          /* 2250 单位行*/

        .global_reg_list = imx415_global_10bit_3864x2192_regs, //把寄存器表挂在模式上

        .reg_list = imx415_linear_10bit_3864x2192_891M_regs,
    },

}; 

static int imx415_enum_mbus_code( //枚举media bus格式
                                struct v4l2_subdev* sd,
                                struct v4l2_subdev_pad_config* cfg,
                                struct v4l2_subdev_mbus_code_enum* code)
{
    if (code->pad != 0) //pad为端口编号,目前只注册了一个,所以不合法的直接返回错误
        return -EINVAL;

    if (code->index != 0) //index为支持的总线格式
        return -EINVAL;

    code->code = imx415_modes[0].bus_fmt;
    return 0;
}



static int imx415_enum_frame_size( //枚举分辨率
    struct v4l2_subdev *sd,
    struct v4l2_subdev_pad_config *cfg,
    struct v4l2_subdev_frame_size_enum *fse)
{
    const struct imx415_mode *mode;

    if (fse->pad != 0)
        return -EINVAL;
    if (fse->index >= ARRAY_SIZE(imx415_modes))
        return -EINVAL;

    mode = &imx415_modes[fse->index];

    if (fse->code != mode->bus_fmt)
        return -EINVAL;

    fse->min_width = mode->width;
    fse->max_width = mode->width;
    fse->min_height = mode->height;
    fse->max_height = mode->height;

    return 0;
}


static int imx415_get_fmt( //获取格式
    struct v4l2_subdev *sd,
    struct v4l2_subdev_pad_config *cfg,
    struct v4l2_subdev_format *fmt)
{
    struct my_imx415 *imx415;
    const struct imx415_mode *mode;

    if (fmt->pad != 0)
        return -EINVAL;

    imx415 = container_of(sd,
                          struct my_imx415,
                          sd);

    mutex_lock(&imx415->mutex);

    mode = imx415->curr_mode;

    fmt->format.width = mode->width;
    fmt->format.height = mode->height;
    fmt->format.code = mode->bus_fmt;
    fmt->format.field = V4L2_FIELD_NONE;
    fmt->format.colorspace =
        V4L2_COLORSPACE_RAW;

    mutex_unlock(&imx415->mutex);

    return 0;
}

static int imx415_set_fmt( //设置格式
    struct v4l2_subdev *sd,
    struct v4l2_subdev_pad_config *cfg,
    struct v4l2_subdev_format *fmt)
{
    struct my_imx415 *imx415;
    const struct imx415_mode *mode;

    if (fmt->pad != 0)
        return -EINVAL;

    imx415 = container_of(sd,
                          struct my_imx415,
                          sd);

    mode = &imx415_modes[0];

    mutex_lock(&imx415->mutex);

    fmt->format.width = mode->width;
    fmt->format.height = mode->height;
    fmt->format.code = mode->bus_fmt;
    fmt->format.field = V4L2_FIELD_NONE;
    fmt->format.colorspace =
        V4L2_COLORSPACE_RAW;

    if (fmt->which == V4L2_SUBDEV_FORMAT_ACTIVE)
        imx415->curr_mode = mode;

    mutex_unlock(&imx415->mutex);

    return 0;
}

static int imx415_enum_frame_interval(
    struct v4l2_subdev *sd,
    struct v4l2_subdev_pad_config *cfg,
    struct v4l2_subdev_frame_interval_enum *fie)
{
    const struct imx415_mode *mode;

    if (fie->pad != 0)
        return -EINVAL;

    if (fie->index >= ARRAY_SIZE(imx415_modes))
        return -EINVAL;

    mode = &imx415_modes[fie->index];

    fie->code = mode->bus_fmt;
    fie->width = mode->width;
    fie->height = mode->height;
    fie->interval = mode->max_fps;

    /* 当前只有线性模式，无HDR */
    fie->reserved[0] = 0;

    return 0;
}


static const struct v4l2_subdev_pad_ops imx415_pad_ops = {
    .enum_mbus_code = imx415_enum_mbus_code,
    .enum_frame_size = imx415_enum_frame_size,
    .enum_frame_interval = imx415_enum_frame_interval,
    .get_fmt = imx415_get_fmt,
    .set_fmt = imx415_set_fmt,
    .get_selection = imx415_get_selection,
};

static int __maybe_unused imx415_reg_write(struct i2c_client* client, u16 reg, u8 value)
{
    u8 buffer[3];
    int ret;
    //imx415使用16位寄存器地址 ,高字节先发送,低字节后发送

    buffer[0] = reg >> 8 & 0xff;
    buffer[1] = reg & 0xff;
    buffer[2] = value;

    ret = i2c_master_send(client, buffer, sizeof(buffer));

    if (ret < 0) {
        dev_err(&client->dev,
                "failed to write register 0x%04x: %d\n",
                reg, ret);
        return ret;
    }

    /*
     * 返回值不是负数，也不一定代表发送完整。
     * 正常情况下必须正好发送3个字节。
     */
    if (ret != sizeof(buffer)) {
        dev_err(&client->dev,
                "incomplete write to register 0x%04x: %d\n",
                reg, ret);
        return -EIO;
    }


    return 0;
}


static int imx415_reg_read(struct i2c_client* client, u16 reg, u8* value)
{
    struct i2c_msg messages[2];
    u8 reg_buffer[2];
    int ret;

    if (!value)
        return -EINVAL;

    reg_buffer[0] = reg >> 8 & 0xff;
    reg_buffer[1] = reg & 0xff;

    messages[0].addr = client->addr; //这是ℹi2c设备的从地址
    messages[0].flags = 0;
    messages[0].len = sizeof(reg_buffer);
    messages[0].buf = reg_buffer;

    messages[1].addr = client->addr;
    messages[1].flags = I2C_M_RD;
    messages[1].len = 1;
    messages[1].buf = value;
    
     ret = i2c_transfer(client->adapter,
                       messages,
                       ARRAY_SIZE(messages));
    if (ret < 0) {
        dev_err(&client->dev,
                "failed to read register 0x%04x: %d\n",
                reg, ret);
        return ret;
    }

    /*
     * i2c_transfer() 成功时返回完成的消息数量，
     * 这里必须完成两条消息，而不是返回读取的字节数。
     */
    if (ret != ARRAY_SIZE(messages)) {
        dev_err(&client->dev,
                "incomplete read from register 0x%04x: %d\n",
                reg, ret);
        return -EIO;
    }

    return 0;

}


static int __maybe_unused imx415_reg_array_write(struct i2c_client* client, const struct imx415_reg* regs)
{
    unsigned int index;
    int ret;

    if (!regs)
    {
        return -EINVAL;
    }

    for ( index = 0; regs[index].address!=IMX415_REG_END; index++)
    {
        ret = imx415_reg_write(client, regs[index].address, regs[index].value);
        if (ret)
            return ret;
    }
    return 0;
}


static int imx415_set_ctrl(struct v4l2_ctrl* ctrl)
{
    //ctrl-val是用户写入的新值
    struct my_imx415* imx415 = container_of(ctrl->handler, struct my_imx415, ctrl_handler);
    struct device* dev = imx415->device; 
    u32 shr0;  //曝光开始的时间 SHR0 = VTS - 曝光行数(exposure)
    s64 exposure_max;
    u32 vts;
    int ret = 0;

    if (!pm_runtime_get_if_in_use(imx415->device)) //当设备在使用时,获得一个PM引用,成功返回1
        return 0;
    

    //改变VBLANK后,一帧的总行数会改变,因此最大曝光行数也需要改变
    if(ctrl->id == V4L2_CID_VBLANK) {
        exposure_max = imx415->curr_mode->height + ctrl->val - 8;


        __v4l2_ctrl_modify_range(
            imx415->exposure,
            imx415->exposure->minimum,
            exposure_max,
            imx415->exposure->step,
            imx415->exposure->default_value);
    }

    switch(ctrl->id)
    {
        case V4L2_CID_EXPOSURE:
       
        shr0 = imx415->cur_vts - ctrl->val;
        ret = imx415_reg_write(imx415->client,     //低8位
                               IMX415_SHR0_REG_L,
                               shr0 & 0xff);
        if (ret)
            goto out;

        ret = imx415_reg_write(imx415->client,    //中8位
                               IMX415_SHR0_REG_M,
                               (shr0 >> 8) & 0xff);
        if (ret)
            goto out;

        ret =imx415_reg_write(imx415->client,   //高8位
                                IMX415_SHR0_REG_H,
                                (shr0 >> 16) & 0x0f);
        goto out;
    
    case V4L2_CID_ANALOGUE_GAIN:
        ret = imx415_reg_write(imx415->client,
                               IMX415_GAIN_REG_L,
                               ctrl->val & 0xff);
        if (ret)
            goto out;

        ret = imx415_reg_write(imx415->client,
                                IMX415_GAIN_REG_H,
                                (ctrl->val >> 8) & 0x07);
        goto out;

    case V4L2_CID_VBLANK:
        vts = imx415->curr_mode->height + ctrl->val;
        imx415->cur_vts = vts;

        ret = imx415_reg_write(imx415->client,
                           IMX415_VTS_REG_L,
                           vts & 0xff);
        if (ret)
            goto out;

        ret = imx415_reg_write(imx415->client,
                           IMX415_VTS_REG_M,
                           (vts >> 8) & 0xff);
        if (ret)
            goto out;

        ret = imx415_reg_write(imx415->client,
                            IMX415_VTS_REG_H,
                            (vts >> 16) & 0x0f);
        goto out;

    default:
        goto out;
    }
out: 
    pm_runtime_put(dev);
    return ret;
}




static const struct v4l2_ctrl_ops imx415_ctrl_ops = {
    .s_ctrl = imx415_set_ctrl,
};

static int imx415_init_controls(struct my_imx415* imx415)
{
    struct v4l2_ctrl_handler* ctrl = &imx415->ctrl_handler;
    const struct imx415_mode *mode = imx415->curr_mode;
    u32 exposure_max;
    u32 hblank;
    u32 vblank;
    int ret;

    ret = v4l2_ctrl_handler_init(ctrl, 6); //初始化一个ctrl_handler 第二个参数是控件数量,v4l2 ctrl的数量
    if (ret)
    {
        return ret;
    }

    ctrl->lock = &imx415->mutex; //将handler的锁指向imx415

    imx415->link_freq = v4l2_ctrl_new_int_menu(ctrl, NULL, 
                                               V4L2_CID_LINK_FREQ, ARRAY_SIZE(imx415_link_freq_menu)-1, 
                                               0, imx415_link_freq_menu);
    

    imx415->pixel_rate = v4l2_ctrl_new_std(ctrl, NULL,   
                                           V4L2_CID_PIXEL_RATE, 
                                           IMX415_PIXEL_RATE,  
                                           IMX415_PIXEL_RATE,  
                                           1, 
                                           IMX415_PIXEL_RATE);    

    exposure_max = mode->vts_def - 8;


    imx415->exposure =
        v4l2_ctrl_new_std(ctrl, //创建并初始化一个标准的、非菜单类型的 V4L2 控件，并把它加入指定的 v4l2_ctrl_handler,
                          &imx415_ctrl_ops, //回调函数表，为NULL表示不需要
                          V4L2_CID_EXPOSURE, //控件类型
                          IMX415_EXPOSURE_MIN, //最小值
                          exposure_max, //最大值
                          IMX415_EXPOSURE_STEP, //变化步长
                          exposure_max); /*默认值*/

    imx415->anal_gain =
        v4l2_ctrl_new_std(ctrl,
                          &imx415_ctrl_ops,
                          V4L2_CID_ANALOGUE_GAIN,
                          IMX415_GAIN_MIN,
                          IMX415_GAIN_MAX,
                          IMX415_GAIN_STEP,
                          IMX415_GAIN_DEFAULT);

    hblank = mode->hts_def - mode->width;
    imx415->hblank =
                    v4l2_ctrl_new_std(ctrl,
                                    NULL,
                                    V4L2_CID_HBLANK,
                                    hblank,
                                    hblank,
                                    1,
                                    hblank);


    vblank = mode->vts_def - mode->height;
    imx415->vblank = 
                    v4l2_ctrl_new_std(ctrl,
                                    &imx415_ctrl_ops,
                                    V4L2_CID_VBLANK,
                                    vblank,
                                    IMX415_VTS_MAX - mode->height,
                                    1,
                                    vblank);

    imx415->cur_vts = mode->vts_def;

    if (ctrl->error) {
        ret = ctrl->error;
        v4l2_ctrl_handler_free(ctrl);
        return ret;
    }

    imx415->sd.ctrl_handler = ctrl;

    return 0;
}

static int imx415_g_frame_interval(struct v4l2_subdev* sd, struct v4l2_subdev_frame_interval* fi)
{
    struct my_imx415* imx415 = container_of(sd, struct my_imx415, sd);
    fi->interval = imx415->curr_mode->max_fps;
    return 0;
}



static int imx415_start_streaming(struct my_imx415* imx415)
{
    const struct imx415_mode* mode = imx415->curr_mode;
    int ret;

    ret = imx415_reg_array_write(imx415->client,mode->global_reg_list); //首先写入公共寄存器初始化
    if (ret) {
        dev_err(imx415->device,
                "failed to write global registers: %d\n",
                ret);
        return ret;
    }
    ret = imx415_reg_array_write(imx415->client, mode->reg_list);
    if (ret) {
        dev_err(imx415->device,
                "failed to write registers: %d\n",
                ret);
        return ret;
    }

    ret = __v4l2_ctrl_handler_setup(&imx415->ctrl_handler);  //遍历 v4l2_ctrl_handler 管理的控件，把这些控件当前保存的值通过 .s_ctrl() 回调重新写入硬件。带双下划线表示函数内部不帮你取得 handler 的互斥锁
    if (ret) {
        dev_err(imx415->device,
            "failed to setup controls: %d\n",
            ret);
    return ret;
    }

    //写 0x3000 = 0x00，进入 streaming
    ret = imx415_reg_write(imx415->client, IMX415_REG_MODE_SELECT, IMX415_MODE_STREAMING);
    if (ret) {
        dev_err(imx415->device,
                "failed to open streaming: %d\n",
                ret);
        return ret;
    }
    return 0;
    
}

static int imx415_stop_streaming(struct my_imx415* imx415)
{
    int ret;
    ret = imx415_reg_write(imx415->client, IMX415_REG_MODE_SELECT, IMX415_MODE_STANDBY);
    if (ret) {
        dev_err(imx415->device,
                "failed to stop streaming: %d\n",
                ret);
        return ret;
    }
    
    
    return 0;

}

static int imx415_s_stream(struct v4l2_subdev *sd, int enable) //enable用来控制开关,1开0关
{
    int ret = 0;
    struct my_imx415* imx415 = container_of(sd, struct my_imx415, sd);
    struct device* dev = imx415->device;
    enable = !!enable;

    mutex_lock(&imx415->mutex); //上锁
    if (enable == imx415->streaming) //现在就是已有的状态,不需要改变
    {   
        printk("already done\n");
        goto unlock;
    }
    else{
        if (enable)
        {
            ret = pm_runtime_resume_and_get(dev); //唤醒设备并持有一个使用引用,成功返回0
            if (ret)
            {
                goto unlock;
            }
            ret = imx415_start_streaming(imx415);
            if (ret)
            {
                pm_runtime_put(dev);
                goto unlock;
            }
            imx415->streaming = true;
        }
        else{
            ret = imx415_stop_streaming(imx415);
            /*
             * 即使standby寄存器写失败，也要释放PM引用。
             * runtime suspend最终会物理断电。
             */
            imx415->streaming = false;
            pm_runtime_put(dev);
        }
        
    }
    

    


unlock:
    mutex_unlock(&imx415->mutex);
    return ret;
}

static const struct v4l2_subdev_video_ops imx415_video_ops = {
    .s_stream = imx415_s_stream, //接口函数
    .g_frame_interval = imx415_g_frame_interval,
};


static const struct v4l2_subdev_ops imx415_subdev_ops = {
    .pad = &imx415_pad_ops, //pad,
    .video = &imx415_video_ops,
    .core = &imx415_core_ops,
};





struct of_device_id of_device_id_imx415[] = {
    {.compatible = "megumi,imx415-megumi"},
    {}

};



static int imx415_get_hw_resource(struct my_imx415* imx415)
//获取硬件资源
{
    struct device* device = imx415->device;
    int ret;
    imx415->xvclk = devm_clk_get(device, "xvclk");
    if (IS_ERR(imx415->xvclk)) {
        ret = PTR_ERR(imx415->xvclk);

        dev_err(device, "failed to get xvclk: %d\n", ret);
        return ret;
    }

    imx415->reset_gpio =
        devm_gpiod_get_optional(device,
                                "reset",
                                GPIOD_OUT_LOW);
    if (IS_ERR(imx415->reset_gpio)) {
        ret = PTR_ERR(imx415->reset_gpio);

        dev_err(device,
                "failed to get reset GPIO: %d\n",
                ret);
        return ret;
    }

    imx415->power_gpio = devm_gpiod_get_optional(device, "power", GPIOD_OUT_LOW);
    if (IS_ERR(imx415->power_gpio)) {
        ret = PTR_ERR(imx415->power_gpio);

        dev_err(device,
                "failed to get power GPIO: %d\n",
                ret);
        return ret;
    }



    return 0;
}

static int imx415_power_on(struct my_imx415 *imx415) //上电函数
{
    struct device* device = imx415->device;
    int ret;



    if (imx415->power_gpio)
    {
        gpiod_set_value_cansleep(imx415->power_gpio,1);   //让GPIO进入逻辑有效状态,cansleep用于允许睡眠的上下文
    }

    usleep_range(10000, 20000);//等待电源稳定

    if (imx415->reset_gpio)   //解除硬件复位
        gpiod_set_value_cansleep(imx415->reset_gpio, 0);

    usleep_range(10000, 20000);


    ret = clk_set_rate(imx415->xvclk, IMX415_XVCLK_FREQ); //设置目标频率
    if (ret) {
        dev_err(device,
                "failed to set xvclk rate: %d\n",
                ret);
        goto err_assert_reset;
    }

    if (clk_get_rate(imx415->xvclk) !=    //检查频率
        IMX415_XVCLK_FREQ) {
        dev_warn(device,
                 "xvclk frequency mismatch: %lu\n",
                 clk_get_rate(imx415->xvclk));
    }

    ret = clk_prepare_enable(imx415->xvclk);  //打开时钟输出
    if (ret) {
        dev_err(device,
                "failed to enable xvclk: %d\n",
                ret);
        goto err_assert_reset;
    }
    usleep_range(20000, 30000);
    return 0;

err_assert_reset:
    if (imx415->reset_gpio)
        gpiod_set_value_cansleep(imx415->reset_gpio, 1);

    if (imx415->power_gpio)
        gpiod_set_value_cansleep(imx415->power_gpio, 0);


    return ret;

}


static void imx415_power_off(struct my_imx415 *imx415) //下电函数
{
    if (imx415->reset_gpio)
        gpiod_set_value_cansleep(imx415->reset_gpio, 1);
    
    clk_disable_unprepare(imx415->xvclk);
    if (imx415->power_gpio)
        gpiod_set_value_cansleep(imx415->power_gpio, 0);

}


static int __maybe_unused imx415_runtime_resume(struct device* dev)
{
    struct i2c_client* client = to_i2c_client(dev);
    struct v4l2_subdev* sd = i2c_get_clientdata(client); 
    struct my_imx415* imx415 = container_of(sd, struct my_imx415, sd);   //获取私有数据

    return imx415_power_on(imx415); //转到上电函数
    
}


static int __maybe_unused imx415_runtime_suspend(struct device* dev) //PM进入suspend状态并下电
{
    struct i2c_client* client = to_i2c_client(dev);
    struct v4l2_subdev* sd = i2c_get_clientdata(client); 
    struct my_imx415* imx415 = container_of(sd, struct my_imx415, sd);   //获取私有数据

    imx415_power_off(imx415); //转到下电函数
    return 0 ;
}



static const struct dev_pm_ops imx415_pm_ops = {
    //SET_RUNTIME_PM_OPS(imx415_runtime_suspend, imx415_runtime_resume, NULL)
    .runtime_resume = imx415_runtime_resume,
    .runtime_suspend = imx415_runtime_suspend,
};


static int imx415_check_sensor_communication(struct my_imx415 *imx415)
{
    struct device *dev = imx415->device;
    u8 value = 0;
    int ret;

    ret = imx415_reg_read(imx415->client,
                          IMX415_REG_INCKSEL4,
                          &value);
    if (ret) {
        dev_err(dev,
                "failed to communicate with sensor: %d\n",
                ret);
        return ret;
    }

    dev_info(dev,
             "INCKSEL4 register: 0x%02x\n",
             value);

    /*
     * 0xe0是复位初始值，但它不是芯片ID。
     * Bootloader或其他代码可能已经修改过该寄存器，
     * 因此不建议仅凭不相等就认定设备不存在。
     */
    if (value != IMX415_INCKSEL4_RESET_VALUE)
        dev_warn(dev,
                 "unexpected INCKSEL4 reset value: 0x%02x\n",
                 value);

    return 0;
}




static int imx415_probe(struct i2c_client* client) {
/*保存client/device
    ↓
获取时钟和GPIO
    ↓
初始化mutex
    ↓
传感器上电
    ↓
读取0x311a验证通信
    ↓
初始化并注册V4L2 subdev*/

    struct my_imx415* imx415;
    struct device* dev = &client->dev;
    struct device_node* node = dev->of_node;
    char facing[2] = {0};
    int ret;
    imx415 = devm_kzalloc(&client->dev, sizeof(struct my_imx415), GFP_KERNEL);
    if (!imx415)
    {
        return -ENOMEM;
    }

    imx415->client = client;
    imx415->device = &client->dev;
    imx415->curr_mode = &imx415_modes[0];

    ret = of_property_read_u32(node,
        RKMODULE_CAMERA_MODULE_INDEX,
        &imx415->module_index);

    ret |= of_property_read_string(node,
        RKMODULE_CAMERA_MODULE_FACING,
        &imx415->module_facing);

    ret |= of_property_read_string(node,
        RKMODULE_CAMERA_MODULE_NAME,
        &imx415->module_name);

    ret |= of_property_read_string(node,
        RKMODULE_CAMERA_LENS_NAME,
        &imx415->lens_name);

    if (ret) {
        dev_err(dev, "could not get module information: %d\n", ret);
        return ret;
    }


    ret = imx415_get_hw_resource(imx415);
    if (ret)
    {
        return ret;
    }
    

    mutex_init(&imx415->mutex);

    ret = imx415_power_on(imx415);
    if (ret)
        goto err_destroy_mutex;


    ret = imx415_check_sensor_communication(imx415);
    if (ret)
    {
        goto err_power_off;
    }

    v4l2_i2c_subdev_init(&imx415->sd, client, &imx415_subdev_ops);

    /*
    * RKAIQ要求Sensor实体名称采用：
    * m<编号>_<方向>_<sensor名称> <I2C设备名>
    */
    if(!strcmp(imx415->module_facing, "back"))
    {
        facing[0] = 'b';
    }
    else
    {
        facing[0] = 'f';
    }
    snprintf(imx415->sd.name, sizeof(imx415->sd.name), "m%02u_%s_%s %s",
            imx415->module_index, facing, IMX415_NAME, dev_name(dev));


    ret = imx415_init_controls(imx415);
        if (ret) {
            dev_err(&client->dev,
            "failed to initialize controls: %d\n", ret);
    goto err_power_off;
}

    imx415->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
    imx415->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR; //标注实体是一个摄像头图像传感器

    imx415->pad.flags = MEDIA_PAD_FL_SOURCE;

    ret = media_entity_pads_init(&imx415->sd.entity, 1, &imx415->pad);

    if (ret)
    {
        dev_err(&client->dev, "failed to init meida pad%d\n", ret);
        goto err_free_ctrl_handler;
    }

    ret = v4l2_async_register_subdev_sensor_common(&imx415->sd); //异步注册
    if (ret)
    {
        dev_err(&client->dev,
            "failed to register IMX415 subdev: %d\n",
            ret);
    goto err_cleanup_entity;
    }

    pm_runtime_set_active(dev); //告诉PM CORE现在设备的实际硬件状态是Active,只是记录状态
    pm_runtime_enable(dev);//正式启用这个设备的 Runtime PM 管理。
    pm_runtime_idle(dev); //检查当前能否休眠
    

    dev_info(&client->dev,
         "async: of_node=%pOF, sd_fwnode=%pfw, dev_fwnode=%pfw, same=%d, bound=%d\n",
         client->dev.of_node,   //设备树节点路径
         imx415->sd.fwnode,     //获取设备的fwnode 是Device Tree 节点,ACPI节点,Software Node的集合
         dev_fwnode(&client->dev), //获取设备的firmware node
         imx415->sd.fwnode == dev_fwnode(&client->dev),
         imx415->sd.notifier != NULL); //异步配对管理,用来解决驱动加载顺序不确定的问题


    return 0;

err_cleanup_entity:
    media_entity_cleanup(&imx415->sd.entity);

err_free_ctrl_handler:
    v4l2_ctrl_handler_free(&imx415->ctrl_handler);

err_power_off:
    imx415_power_off(imx415);

err_destroy_mutex:
    mutex_destroy(&imx415->mutex);
    return ret;
}

static int imx415_remove(struct i2c_client* client) {
    struct my_imx415* imx415;
    struct v4l2_subdev* sd;
    sd = i2c_get_clientdata(client);
    imx415 = container_of(sd, struct my_imx415, sd);



    v4l2_async_unregister_subdev(sd);
    media_entity_cleanup(&imx415->sd.entity);
    v4l2_ctrl_handler_free(&imx415->ctrl_handler);

    pm_runtime_disable(&client->dev); //关闭Runtime PM的机制,不再允许 PM Core 自动调用 runtime_suspend/runtime_resume,但仍然保存禁用前的状态记录

    if (!pm_runtime_status_suspended(&client->dev)) //读取状态记录,不关心Runtime PM 当前是否启用
    imx415_power_off(imx415); 

    pm_runtime_set_suspended(&client->dev); //PM CORE 将设备标记为不可用状态

    mutex_destroy(&imx415->mutex);

    dev_info(&client->dev,
             "IMX415 subdev removed\n");
    return 0;
}


static struct i2c_driver imx415_i2c_driver ={
    .probe_new = imx415_probe,
    .remove = imx415_remove,
    .driver = {
        .name = "megumi,imx415-megumi", //驱动自身名
        .of_match_table = of_device_id_imx415,
        .pm = &imx415_pm_ops,
    },
    
};

static int imx415_init(void)
{
    i2c_register_driver(THIS_MODULE, &imx415_i2c_driver);
    return 0;
}

static void imx415_exit(void)
{
    i2c_del_driver(&imx415_i2c_driver);
}

module_init(imx415_init);
module_exit(imx415_exit);
MODULE_LICENSE("GPL");