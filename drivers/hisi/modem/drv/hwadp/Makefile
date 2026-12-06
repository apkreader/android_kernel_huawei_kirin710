ifeq ($(strip $(llt_gcov)),y)
GCOV_PROFILE := y
endif

-include $(srctree)/drivers/hisi/modem/config/product/$(OBB_PRODUCT_NAME)/config/balong_product_config.mk

KBUILD_CPPFLAGS +=	-I$(srctree)/drivers/hisi/modem/drv/om/common \
                    -I$(srctree)/drivers/hisi/modem/drv/om/dump \
                    -I$(srctree)/drivers/hisi/modem/drv/om/oms\
                    -I$(srctree)/drivers/hisi/modem/drv/om/log \
                    -I$(srctree)/drivers/hisi/modem/drv/om/sys_view \
		    -I$(srctree)/drivers/modem/drv/om/usbtrace

obj-$(CONFIG_HW_IP_BASE_ADDR)	+= hwadp_balong.o hwadp_core.o hwadp_debug.o

ifeq ($(strip $(CFG_CONFIG_MALLOC_UNIFIED)),YES)
obj-y += malloc_interface.o
endif

subdir-ccflags-y := -Werror
