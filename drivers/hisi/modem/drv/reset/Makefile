ifeq ($(strip $(llt_gcov)),y)
GCOV_PROFILE := y
endif

obj-$(CONFIG_BALONG_MODEM_RESET)        += reset_balong.o

EXTRA_CFLAGS += -I$(srctree)/drivers/hisi/tzdriver \
                -I$(srctree)/drivers/tzdriver

subdir-ccflags-y := -Werror
