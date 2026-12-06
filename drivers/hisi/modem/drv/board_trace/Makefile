#gcov
ifeq ($(strip $(llt_gcov)),y)
GCOV_PROFILE := y
endif

KBUILD_CPPFLAGS += -I$(srctree)/drivers/hisi/modem/drv/hds

obj-y     += board_trace_balong.o
