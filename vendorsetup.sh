#!/bin/bash

echo "Clonning IMS"
git clone -b android-16-qpr2 https://github.com/Adarsh0127-Elite/android_vendor_mediatek_ims.git vendor/mediatek/ims

if [ -d frameworks/native ] && ! grep -q "support_mtk_ged_kpi" frameworks/native/libs/gui/Android.bp; then
    echo "Applying MTK GED KPI patch to frameworks/native"
    git -C frameworks/native fetch --depth=2 https://github.com/oplus-mt6895/android_frameworks_native.git lineage-23.2 \
        && git -C frameworks/native cherry-pick --no-edit FETCH_HEAD
fi

