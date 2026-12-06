#
# Makefile for the memory technology device drivers.
#

# Core functionality.
-include $(srctree)/drivers/hisi/modem/config/product/$(OBB_PRODUCT_NAME)/config/balong_product_config.mk

obj-y				+= debug/
obj-y				+= ppm/
obj-y				+= cpm/
obj-y				+= scm/

KBUILD_CPPFLAGS += -I$(srctree)/drivers/hisi/modem/drv/diag/scm \
                   -I$(srctree)/drivers/hisi/modem/drv/diag/cpm \
                   -I$(srctree)/drivers/hisi/modem/drv/diag/ppm \
				   -I$(srctree)/drivers/hisi/modem/drv/diag/debug \



