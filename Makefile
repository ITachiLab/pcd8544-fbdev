obj-m+=pcd8544.o

all:
	make -C /lib/modules/$(shell uname -r)/build/ M=$(PWD) modules
clean:
	make -C /lib/modules/$(shell uname -r)/build/ M=$(PWD) clean
dt:
	dtc -O dtb -o pcd8544.dtbo -b 0 -@ pcd8544.dts
install:
	make -C /lib/modules/`uname -r`/build M=$PWD modules_install