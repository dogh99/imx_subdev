#include <linux/module.h>
#include <linux/i2c.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/regulator/consumer.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/of_device.h>

#include <media/media-entity.h>
#include <media/v4l2-common.h>
#include <media/v4l2-subdev.h>
#include <media/v4l2-async.h>
#include <media/v4l2-ctrls.h>

#define IMX415_REG_END 0xffff
#define IMX415_XVCLK_FREQ 37125000 //外部输入时钟频率
#define IMX415_REG_INCKSEL4          0x311a
#define IMX415_INCKSEL4_RESET_VALUE  0xe0


struct my_imx415{
    struct device* device;
    struct i2c_client* client;

    //V4l2 subdev
    struct v4l2_subdev sd;
    struct media_pad pad; //负责描述每个模块有什么输入与输出

    //硬件资源
    struct clk* xvclk;   //外部输入时钟
    struct gpio_desc* reset_gpio; //imx415硬件复位
    struct gpio_desc* power_gpio;
    
   const struct imx415_mode* curr_mode;

    struct mutex mutex;

};

struct imx415_reg {    //寄存器表中的一项
    u16 address;
    u8 value;
};


/*
真实寄存器表可以这样表达：
static const struct imx415_reg imx415_test_regs[] = {
    { 0x3000, 0x01 },
    { 0x3002, 0x01 },
    { IMX415_REG_END, 0x00 },
};
*/

//模式结构体
struct imx415_mode {
    u32 width; //图像尺寸
    u32 height;
    u32 bus_fmt; //media bus格式

    struct v4l2_fract max_fps;   //最大帧率

    u32 hts_def;   //一行总共占用的像素时钟周期数
    u32 vts_def;   //一帧总共占用的行周期数

    const struct imx415_reg* reg_list;  //该模式对应的寄存器表
};

//定义一个模式
struct imx415_mode imx415_modes[] = {
    {
        .width = 3864,
        .height = 2192,

        /*
         * Bayer顺序后面还需要结合实际画面确认。
         * 先沿用Rockchip BSP模式。
         */
        .bus_fmt = MEDIA_BUS_FMT_SGBRG10_1X10,

        .max_fps = {
            .numerator = 10000,
            .denominator = 300000,
        },

        /*
         * HTS/VTS之后从官方模式表确认。
         * 当前格式协商阶段暂时可以不使用。
         */
        .hts_def =  0x044c * 4 * 2,  /* 8800 */
        .vts_def = 0x08ca,          /* 2250 */

        .reg_list = NULL,
    },

}; 

static int imx415_enum_mbus_code( //枚举media bus格式
                                struct v4l2_subdev* sd,
                                struct v4l2_subdev_pad_config* cfg,
                                struct v4l2_subdev_mbus_code_enum* code)
{
    if (code->pad != 0)
        return -EINVAL;

    if (code->index != 0)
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


static const struct v4l2_subdev_pad_ops imx415_pad_ops = {
    .enum_mbus_code = imx415_enum_mbus_code,
    .enum_frame_size = imx415_enum_frame_size,
    .get_fmt = imx415_get_fmt,
    .set_fmt = imx415_set_fmt,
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


static int __maybe_unused imx415_reg_array_write(struct i2c_client* client, struct imx415_reg* regs)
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




static const struct v4l2_subdev_ops imx415_subdev_ops = {
    .pad = &imx415_pad_ops, //pad,
};





struct of_device_id of_device_id_imx415[] = {
    {.compatible = "megumi,imx415"},
    {}

};



static int imx415_get_hw_resource(struct my_imx415* imx415)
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
    int ret;
    imx415 = devm_kzalloc(&client->dev, sizeof(struct my_imx415), GFP_KERNEL);
    if (!imx415)
    {
        return -ENOMEM;
    }

    imx415->client = client;
    imx415->device = &client->dev;
    imx415->curr_mode = &imx415_modes[0];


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
        return ret;
    }

    v4l2_i2c_subdev_init(&imx415->sd, client, &imx415_subdev_ops);

    imx415->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
    imx415->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR; //标注实体是一个摄像头图像传感器

    imx415->pad.flags = MEDIA_PAD_FL_SOURCE;

    ret = media_entity_pads_init(&imx415->sd.entity, 1, &imx415->pad);

    if (ret)
    {
        dev_err(&client->dev, "failed to init meida pad%d\n", ret);
        goto err_power_off;
    }

    ret = v4l2_async_register_subdev_sensor_common(&imx415->sd); //异步注册
    if (ret)
    {
        dev_err(&client->dev,
            "failed to register IMX415 subdev: %d\n",
            ret);
    goto err_cleanup_entity;
    }
    

    dev_info(&client->dev, "IMX415 probe success\n");


    return 0;

err_cleanup_entity:
    media_entity_cleanup(&imx415->sd.entity);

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
    imx415_power_off(imx415);

    mutex_destroy(&imx415->mutex);

    dev_info(&client->dev,
             "IMX415 subdev removed\n");
    return 0;
}


static struct i2c_driver imx415_i2c_driver ={
    .probe_new = imx415_probe,
    .remove = imx415_remove,
    .driver = {
        .name = "megumi,imx415", //驱动自身名
        .of_match_table = of_device_id_imx415,
    }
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