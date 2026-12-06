ifeq ($(strip $(llt_gcov)),y)
GCOV_PROFILE := y
endif

-include $(srctree)/drivers/hisi/modem/config/product/$(OBB_PRODUCT_NAME)/config/balong_product_config.mk
EXTRA_CFLAGS += -I$(srctree)/drivers/tzdriver \
                -I$(srctree)/drivers/hisi/tzdriver \
		-I$(srctree)/scripts/dtc/libfdt

obj-y		    += load_image.o

ifeq ($(strip $(CFG_CONFIG_COLD_PATCH)),YES)
obj-y           += modem_cold_patch.o
else
obj-y           += modem_cold_patch_stub.o
endif

ifeq ($(strip $(CFG_FEATURE_DELAY_MODEM_INIT)),FEATURE_ON)
obj-y		    += loadm_phone.o
else
obj-y		    += loadm_mbb.o
endif

subdir-ccflags-y := -Werror
ifeq ($(bbit_type),nr)
subdir-ccflags-y += -DBBIT_TYPE_NR=FEATURE_ON
endif
