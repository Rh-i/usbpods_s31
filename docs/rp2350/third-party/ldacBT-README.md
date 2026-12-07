# ldacBT

AOSP libldac 调度器（dispatcher）

https://android.googlesource.com/platform/external/libldac

> 本文是 ldacBT README 的简体中文译文。英文原版已按整理要求删除；版权与许可证原文见 [../../3rd-party/ldacBT/LICENSE](../../3rd-party/ldacBT/LICENSE)、[../../3rd-party/ldacBT/libldac/LICENSE](../../3rd-party/ldacBT/libldac/LICENSE) 和 [../../3rd-party/ldacBT/libldac/NOTICE](../../3rd-party/ldacBT/libldac/NOTICE)。

## 构建

```bash
git clone https://github.com/EHfive/ldacBT.git
cd ldacBT
git submodule update --init
```

----------

```bash
mkdir build && cd build
cmake \
    -DCMAKE_INSTALL_PREFIX=/usr \
    -DINSTALL_LIBDIR=/usr/lib \
    -DLDAC_SOFT_FLOAT=OFF \
    ../
make DESTDIR=$DEST_DIR install
```

### CMake 选项

| 选项/定义 | 说明 | 默认值 |
|--------|-------------|---------------|
|CMAKE_INSTALL_PREFIX|
|INSTALL_LIBDIR|共享库目录路径|${CMAKE_INSTALL_PREFIX}/lib|
|INSTALL_INCLUDEDIR|头文件包含目录路径|${CMAKE_INSTALL_PREFIX}/include|
|INSTALL_PKGCONFIGDIR|pkg-config 目录路径|${INSTALL_LIBDIR}/pkgconfig|
|INSTALL_LDAC_INCLUDEDIR|ldacBT 头文件目录路径|${INSTALL_INCLUDEDIR}/ldac|
|LDAC_SOFT_FLOAT|内部软浮点功能 ON/OFF|OFF|

## 版权

### libldac

```
 Copyright (C) 2013 - 2016 Sony Corporation
 
  Licensed under the Apache License, Version 2.0 (the "License");
  you may not use this file except in compliance with the License.
  You may obtain a copy of the License at
 
       http://www.apache.org/licenses/LICENSE-2.0
 
  Unless required by applicable law or agreed to in writing, software
  distributed under the License is distributed on an "AS IS" BASIS,
  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
  See the License for the specific language governing permissions and
  limitations under the License.
```

NOTICE

```
---------------
 Certification
---------------
   Taking the certification process is required to use LDAC in your products.
   For the detail of certification process, see the following URL:
      https://www.sony.net/Products/LDAC/aosp/

```

### 本仓库

```
 Copyright 2018-2019 Huang-Huang Bao

  Licensed under the Apache License, Version 2.0 (the "License");
  you may not use this file except in compliance with the License.
  You may obtain a copy of the License at

       http://www.apache.org/licenses/LICENSE-2.0

  Unless required by applicable law or agreed to in writing, software
  distributed under the License is distributed on an "AS IS" BASIS,
  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
  See the License for the specific language governing permissions and
  limitations under the License.
```
