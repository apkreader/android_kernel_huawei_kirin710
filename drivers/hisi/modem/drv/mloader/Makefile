ifeq ($(strip $(llt_gcov)),y)
GCOV_PROFILE := y
endif

-include $(srctree)/drivers/hisi/modem/config/product/$(OBB_PRODUCT_NAME)/config/balong_product_config.mk
EXTRA_CFLAGS += -I$(srctree)/drivers/tzdriver \
				-I$(srctree)/drivers/hisi/tzdriver \
				-I$(srctree)/scripts/dtc/libfdt

obj-y		    += mloader_comm.o
obj-y			+= mloader_load_image.o

ifeq ($(strip $(CFG_CONFIG_LOAD_SEC_IMAGE)),YES)
obj-y		    += mloader_load_image_sec.o
else
obj-y		    += mloader_load_image_unsec.o
endif

obj-y           += modem_cold_patch_stub.o

subdir-ccflags-y := -Werror
