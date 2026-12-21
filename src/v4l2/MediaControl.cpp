/*
 * Copyright (C) 2011 The Android Open Source Project
 * Copyright (C) 2015-2026 Intel Corporation
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define LOG_TAG MediaControl

#include "MediaControl.h"

#include <linux/v4l2-mediabus.h>
#include <linux/videodev2.h>

#include <stack>
#include <string>

#include "Parameters.h"
#include "PlatformData.h"
#include "SysCall.h"
#include "V4l2DeviceFactory.h"
#include "iutils/CameraLog.h"
#include "iutils/Errors.h"
#include "iutils/Utils.h"

using std::string;
using std::vector;

namespace icamera {

struct MediaLink {
    MediaPad* source;
    MediaPad* sink;
    MediaLink* twin;
    uint32_t flags;
    uint32_t padding[3];
};

struct MediaPad {
    MediaEntity* entity;
    uint32_t index;
    uint32_t flags;
    uint32_t padding[3];
};

struct MediaEntity {
    media_entity_desc info;
    MediaPad* pads;
    MediaLink* links;
    unsigned int maxLinks;
    unsigned int numLinks;

    char devname[32];
    char acpiname[64];
};

static const string ivscName = "Intel IVSC CSI";
MediaControl* MediaControl::sInstance = nullptr;
Mutex MediaControl::sLock;

MediaControl* MediaControl::getMediaControlInstance() {
    MediaControl* mediaControlInstance = nullptr;

    for (int i = 0; i < MEDIA_DEVICE_MAX_NUM; i++) {
        std::string fileName = MEDIA_CTL_DEV_NAME;
        fileName.append(std::to_string(i));

        struct stat fileStat = {};
        int ret = stat(fileName.c_str(), &fileStat);
        if (ret != 0) {
            LOG1("%s: There is no file %s", __func__, fileName.c_str());
            continue;
        }

        SysCall* sc = SysCall::getInstance();
        int fd = sc->open(fileName.c_str(), O_RDWR);
        if (fd < 0) {
            LOG1("%s, Open media device(%s) failed: %s", __func__, fileName.c_str(),
                 strerror(errno));
            break;
        }

        media_device_info info;
        ret = sc->ioctl(fd, MEDIA_IOC_DEVICE_INFO, &info);
        if ((ret != -1) &&
            (0 == strncmp(info.driver, MEDIA_DRIVER_NAME, strlen(MEDIA_DRIVER_NAME)))) {
            mediaControlInstance = new MediaControl(fileName.c_str());
        }

        if (sc->close(fd) < 0) {
            LOGW("Failed to close media device %s:%s", fileName.c_str(), strerror(errno));
        }

        if (mediaControlInstance) {
            LOG1("%s: media device name:%s", __func__, fileName.c_str());
            break;
        }
    }

    return mediaControlInstance;
}

/*static*/ MediaControl* MediaControl::getInstance() {
    AutoMutex lock(sLock);
    if (!sInstance) {
        sInstance = getMediaControlInstance();
    }
    return sInstance;
}

void MediaControl::releaseInstance() {
    LOG1("%s", __func__);
    AutoMutex lock(sLock);

    if (sInstance) {
        delete sInstance;
        sInstance = nullptr;
    }
}

MediaControl::MediaControl(const char* devName)
        : mDevName(devName),
// VIRTUAL_CHANNEL_S
          mIsMediaCtlSetup(false),
// VIRTUAL_CHANNEL_E
          mMediaCfgId(IPU6_DOWNSTREAM_MEDIA_CFG) {
    LOG1("@%s device: %s", __func__, devName);
}

MediaControl::~MediaControl() {
    LOG1("@%s", __func__);
}

int MediaControl::initEntities() {
    LOG1("@%s", __func__);

    mEntities.reserve(100);

    int ret = enumInfo();
    if (ret != 0) {
        LOGE("Enum Info failed.");
        return -1;
    }

    return 0;
}

void MediaControl::clearEntities() {
    LOG1("@%s", __func__);

    auto entity = mEntities.begin();
    while (entity != mEntities.end()) {
        delete[] entity->pads;
        entity->pads = nullptr;
        delete[] entity->links;
        entity->links = nullptr;
        entity = mEntities.erase(entity);
    }
}

MediaEntity* MediaControl::getEntityByName(const char* name) {
    CheckAndLogError(!name, nullptr, "Invalid Entity name");

    for (auto& entity : mEntities) {
        if (strcmp(name, entity.info.name) == 0) {
            return &entity;
        }
    }

    return nullptr;
}

int MediaControl::getEntityIdByName(const char* name) {
    MediaEntity* entity = getEntityByName(name);
    if (!entity) {
        return -1;
    }

    return entity->info.id;
}

std::string MediaControl::acpiName2EntityName(const std::string& acpiName,
                                              const std::string& entityPrefix) {
    for (auto& entity : mEntities) {
        if (strcmp(entity.acpiname, acpiName.c_str()) == 0 &&
            strncmp(entity.info.name, entityPrefix.c_str(), entityPrefix.size()) == 0) {
            return std::string(entity.info.name);
        }
    }

    return "";
}

// Empty if the entity has no subdev node or no streams API routing.
static std::vector<v4l2_subdev_route> getRoutes(const MediaEntity* entity) {
    std::string devName;
    CameraUtils::getSubDeviceName(entity->info.name, devName);

    std::vector<v4l2_subdev_route> routes(64);
    uint32_t num = routes.size();
    V4L2Subdevice subDev(devName);
    if (devName.find("/dev/") == std::string::npos || subDev.Open(O_RDWR) != 0 ||
        subDev.GetRouting(routes.data(), &num) != 0) {
        num = 0;
    }
    routes.resize(num);
    return routes;
}

// Follows 'stream' out of 'pad' (any pad if < 0) through active routes to the IPU CSI2 receiver.
static int findDownstreamCsiPort(const MediaEntity* entity, int pad, uint32_t stream,
                                 int* linkIdx) {
    static const char* csiTag = " CSI2 ";

    for (unsigned int i = 0U; i < entity->numLinks; ++i) {
        const MediaLink& link = entity->links[i];
        if (link.source->entity != entity) continue;
        if (pad >= 0 && link.source->index != static_cast<uint32_t>(pad)) continue;

        const MediaEntity* sink = link.sink->entity;
        const std::vector<v4l2_subdev_route> routes = getRoutes(sink);
        const char* tag = strstr(sink->info.name, csiTag);
        if (tag != nullptr && strncmp(sink->info.name, "Intel ", 6) == 0) {
            // CSI2 pad 0 is the sink, so source pad N feeds capture N - 1.
            *linkIdx = static_cast<int>(stream);
            for (const auto& r : routes) {
                if ((r.flags & V4L2_SUBDEV_ROUTE_FL_ACTIVE) && r.sink_pad == link.sink->index &&
                    r.sink_stream == stream) {
                    *linkIdx = static_cast<int>(r.source_pad) - 1;
                }
            }
            return atoi(tag + strlen(csiTag));
        }

        if (routes.empty()) {
            int port = findDownstreamCsiPort(sink, -1, stream, linkIdx);
            if (port >= 0) return port;
            continue;
        }

        for (const auto& r : routes) {
            if ((r.flags & V4L2_SUBDEV_ROUTE_FL_ACTIVE) && r.sink_pad == link.sink->index &&
                r.sink_stream == stream) {
                return findDownstreamCsiPort(sink, static_cast<int>(r.source_pad), r.source_stream,
                                             linkIdx);
            }
        }
    }

    return -1;
}

int MediaControl::getCsiPortByAcpiName(const std::string& acpiName, const std::string& entityPrefix,
                                       int* linkIdx) {
    MediaEntity* sensor =
        acpiName.empty() ? nullptr
                         : getEntityByName(acpiName2EntityName(acpiName, entityPrefix).c_str());
    if (sensor == nullptr) return -1;

    *linkIdx = 0;
    return findDownstreamCsiPort(sensor, -1, 0U, linkIdx);
}

int MediaControl::resetAllLinks() {
    LOG1("@%s", __func__);

    for (auto& entity : mEntities) {
        for (uint32_t j = 0; j < entity.numLinks; j++) {
            MediaLink* link = &entity.links[j];

            if (link->flags & MEDIA_LNK_FL_IMMUTABLE ||
                link->source->entity->info.id != entity.info.id) {
                continue;
            }
            int ret = setupLink(link->source, link->sink, link->flags & ~MEDIA_LNK_FL_ENABLED);

            if (ret < 0) return ret;
        }
    }

    return 0;
}

// VIRTUAL_CHANNEL_S
int MediaControl::resetAllRoutes(int cameraId) {
    LOG1("<id%d> %s", cameraId, __func__);

    for (MediaEntity& entity : mEntities) {
        struct v4l2_subdev_route routes[entity.info.pads];
        uint32_t numRoutes = entity.info.pads;

        string subDeviceNodeName;
        subDeviceNodeName.clear();
        CameraUtils::getSubDeviceName(entity.info.name, subDeviceNodeName);
        if (subDeviceNodeName.find("/dev/") == std::string::npos) {
            continue;
        }

        V4L2Subdevice* subDev = V4l2DeviceFactory::getSubDev(cameraId, subDeviceNodeName);
        int ret = subDev->GetRouting(routes, &numRoutes);
        if (ret != 0) {
            continue;
        }

        for (uint32_t j = 0; j < numRoutes; j++) {
            routes[j].flags &= ~V4L2_SUBDEV_ROUTE_FL_ACTIVE;
        }

        ret = subDev->SetRouting(routes, numRoutes);
        if (ret < 0) {
            LOGW("@%s, setRouting ret:%d", __func__, ret);
        }
    }

    return OK;
}
// VIRTUAL_CHANNEL_E

int MediaControl::setupLink(MediaPad* source, MediaPad* sink, uint32_t flags) {
    MediaLink* link = nullptr;
    media_link_desc ulink;
    uint32_t i;
    int ret = 0;

    SysCall* sc = SysCall::getInstance();

    int fd = openDevice();
    if (fd < 0) goto done;

    for (i = 0; i < source->entity->numLinks; i++) {
        link = &source->entity->links[i];

        if (link->source->entity == source->entity && link->source->index == source->index &&
            link->sink->entity == sink->entity && link->sink->index == sink->index)
            break;
    }

    if (i == source->entity->numLinks) {
        LOGE("%s: Link not found", __func__);
        ret = -ENOENT;
        goto done;
    }

    /* source pad */
    memset(&ulink, 0, sizeof(media_link_desc));
    ulink.source.entity = source->entity->info.id;
    ulink.source.index = source->index;
    ulink.source.flags = MEDIA_PAD_FL_SOURCE;

    /* sink pad */
    ulink.sink.entity = sink->entity->info.id;
    ulink.sink.index = sink->index;
    ulink.sink.flags = MEDIA_PAD_FL_SINK;

    if (link) ulink.flags = flags | (link->flags & MEDIA_LNK_FL_IMMUTABLE);

    if (Log::isDumpMediaInfo()) dumpLinkDesc(&ulink, 1);

    ret = sc->ioctl(fd, MEDIA_IOC_SETUP_LINK, &ulink);
    if (ret == -1) {
        ret = -errno;
        LOGE("Unable to setup link (%s)", strerror(errno));
        goto done;
    }

    if (link) {
        link->flags = ulink.flags;
        link->twin->flags = ulink.flags;
    }

    ret = 0;

done:
    closeDevice(fd);
    return ret;
}

int MediaControl::setupLink(uint32_t srcEntity, uint32_t srcPad, uint32_t sinkEntity,
                            uint32_t sinkPad, bool enable) {
    LOG1("@%s srcEntity %d srcPad %d sinkEntity %d sinkPad %d enable %d", __func__, srcEntity,
         srcPad, sinkEntity, sinkPad, enable);

    for (auto& entity : mEntities) {
        for (uint32_t j = 0; j < entity.numLinks; j++) {
            MediaLink* link = &entity.links[j];

            if ((link->source->entity->info.id == srcEntity) && (link->source->index == srcPad) &&
                (link->sink->entity->info.id == sinkEntity) && (link->sink->index == sinkPad)) {
                if (enable)
                    link->flags |= MEDIA_LNK_FL_ENABLED;
                else
                    link->flags &= ~MEDIA_LNK_FL_ENABLED;

                return setupLink(link->source, link->sink, link->flags);
            }
        }
    }

    return -1;
}

int MediaControl::openDevice() {
    int fd;
    LOG1("@%s %s", __func__, mDevName.c_str());

    SysCall* sc = SysCall::getInstance();

    fd = sc->open(mDevName.c_str(), O_RDWR);
    if (fd < 0) {
        LOGE("Failed to open media device %s: %s", mDevName.c_str(), strerror(errno));
        return UNKNOWN_ERROR;
    }

    return fd;
}

void MediaControl::closeDevice(int fd) {
    LOG1("@%s, fd %d", __func__, fd);

    if (fd < 0) return;

    SysCall* sc = SysCall::getInstance();

    if (sc->close(fd) < 0) {
        LOGE("Failed to close media device %s: %s", mDevName.c_str(), strerror(errno));
    }
}

void MediaControl::dumpInfo(media_device_info& devInfo) {
    LOGI("Media controller API version %u.%u.%u\n\n", (devInfo.media_version << 16) & 0xff,
         (devInfo.media_version << 8) & 0xff, (devInfo.media_version << 0) & 0xff);

    LOGI("Media device information\n"
         "------------------------\n"
         "driver          %s\n"
         "model           %s\n"
         "serial          %s\n"
         "bus info        %s\n"
         "hw revision     0x%x\n"
         "driver version  %u.%u.%u\n\n",
         devInfo.driver, devInfo.model, devInfo.serial, devInfo.bus_info, devInfo.hw_revision,
         (devInfo.driver_version << 16) & 0xff, (devInfo.driver_version << 8) & 0xff,
         (devInfo.driver_version << 0) & 0xff);

    for (uint32_t i = 0; i < sizeof(devInfo.reserved) / sizeof(uint32_t); i++)
        LOGI("reserved[%u] %d", i, devInfo.reserved[i]);
}

int MediaControl::enumInfo() {
    SysCall* sc = SysCall::getInstance();

    if (mEntities.size() > 0) return 0;

    int fd = openDevice();
    if (fd < 0) {
        LOGE("Open device failed.");
        return fd;
    }

    media_device_info info;
    int ret = sc->ioctl(fd, MEDIA_IOC_DEVICE_INFO, &info);
    if (ret < 0) {
        LOGE("Unable to retrieve media device information for device %s (%s)", mDevName.c_str(),
             strerror(errno));
        goto done;
    }

    if (Log::isDumpMediaInfo()) dumpInfo(info);

    ret = enumEntities(fd, info);
    if (ret < 0) {
        LOGE("Unable to enumerate entities for device %s", mDevName.c_str());
        goto done;
    }

    LOG1("Found %lu entities, enumerating pads and links", mEntities.size());

    ret = enumLinks(fd);
    if (ret < 0) {
        LOGE("Unable to enumerate pads and linksfor device %s", mDevName.c_str());
        goto done;
    }

    ret = 0;

done:
    closeDevice(fd);
    return ret;
}

void MediaControl::dumpEntityDesc(media_entity_desc& desc, media_device_info& devInfo) {
    LOGI("id %d", desc.id);
    LOGI("name %s", desc.name);
    LOGI("type 0x%x", desc.type);
    LOGI("revision %d", desc.revision);
    LOGI("flags %d", desc.flags);
    LOGI("group_id %d", desc.group_id);
    LOGI("pads %d", desc.pads);
    LOGI("links %u", desc.links);

    for (uint32_t i = 0; i < sizeof(desc.reserved) / sizeof(uint32_t); i++)
        LOGI("reserved[%u] %d", i, devInfo.reserved[i]);
}

int MediaControl::enumEntities(int fd, media_device_info& devInfo) {
    int mediaCfgId = IPU6_MEDIA_CFG_MAX;
    MediaEntity entity;
    uint32_t id;
    int ret;
    SysCall* sc = SysCall::getInstance();

    for (id = 0, ret = 0;; id = entity.info.id) {
        memset(&entity, 0, sizeof(MediaEntity));
        entity.info.id = id | MEDIA_ENT_ID_FLAG_NEXT;

        ret = sc->ioctl(fd, MEDIA_IOC_ENUM_ENTITIES, &entity.info);
        if (ret < 0) {
            ret = errno != EINVAL ? -errno : 0;
            break;
        }

        if (mediaCfgId == IPU6_MEDIA_CFG_MAX) {
            if (!strncmp(entity.info.name, IPU6_DOWNSTREAM_ENTITY, strlen(IPU6_DOWNSTREAM_ENTITY)))
                mediaCfgId = IPU6_DOWNSTREAM_MEDIA_CFG;
            else if (!strncmp(entity.info.name, IPU6_UPSTREAM_ENTITY,
                     strlen(IPU6_UPSTREAM_ENTITY)))
                mediaCfgId = IPU6_UPSTREAM_MEDIA_CFG;
        }

        if (Log::isDumpMediaInfo()) dumpEntityDesc(entity.info, devInfo);

        /* Number of links (for outbound links) plus number of pads (for
         * inbound links) is a good safe initial estimate of the total
         * number of links.
         */
        entity.maxLinks = entity.info.pads + entity.info.links;

        entity.pads = new MediaPad[entity.info.pads];
        entity.links = new MediaLink[entity.maxLinks];
        populateEntityNamesFromSysfs(&entity);
        mEntities.push_back(entity);

        /* Note: carefully to move the follow setting. It must be behind of
         * push_back to mEntities:
         * 1. if entity is not pushed back to mEntities, getEntityById will
         * return NULL.
         * 2. we can't set entity.pads[i].entity to &entity direct. Because,
         * entity is stack variable, its scope is just this function.
         */
        for (uint32_t i = 0; i < entity.info.pads; ++i) {
            entity.pads[i].entity = getEntityById(entity.info.id);
        }
    }

    if (ret != 0)
        return ret;

    if (mediaCfgId != IPU6_MEDIA_CFG_MAX)
        mMediaCfgId = mediaCfgId;

    if ((!strcmp(devInfo.model, IPU6_DOWNSTREAM_DEV_MODEL) &&
         mMediaCfgId != IPU6_DOWNSTREAM_MEDIA_CFG) ||
        (!strcmp(devInfo.model, IPU6_UPSTREAM_DEV_MODEL) &&
         mMediaCfgId != IPU6_UPSTREAM_MEDIA_CFG)) {
        LOGE("Invalid media configuration id %d for %s", mMediaCfgId, devInfo.model);
        return -EINVAL;
    }

    return OK;
}

int MediaControl::populateEntityNamesFromSysfs(MediaEntity* entity) {
    char sysName[MAX_SYS_NAME] = {'\0'};
    char target[MAX_TARGET_NAME] = {'\0'};
    int ret;

    if (!entity) {
        LOGE("entity is null.");
        return -EINVAL;
    }

    ret = snprintf(sysName, MAX_SYS_NAME, "/sys/dev/char/%u:%u", entity->info.v4l.major,
                   entity->info.v4l.minor);
    if (ret <= 0) {
        LOGE("create sysName failed ret %d.", ret);
        return -EINVAL;
    }

    ret = readlink(sysName, target, MAX_TARGET_NAME);
    if (ret <= 0) {
        LOGE("readlink sysName %s failed ret %d.", sysName, ret);
        return -EINVAL;
    }
    target[MAX_TARGET_NAME - 1] = '\0';

    char* d = strrchr(target, '/');
    if (!d) {
        LOGE("target is invalid %s.", target);
        return -EINVAL;
    }
    d++; /* skip '/' */

    char* t = strstr(d, "dvb");
    if (t && t == d) {
        t = strchr(t, '.');
        if (!t) {
            LOGE("target is invalid %s.", target);
            return -EINVAL;
        }
        *t = '/';
        d += 3; /* skip "dvb" */
        snprintf(entity->devname, sizeof(entity->devname), "/dev/dvb/adapter%s", d);
    } else {
        snprintf(entity->devname, sizeof(entity->devname), "/dev/%s", d);
    }

    strlcat(sysName, "/device/firmware_node/path", sizeof(sysName));
    FILE* fp = fopen(sysName, "rb");
    if (fp) {
        if (!fgets(entity->acpiname, sizeof(entity->acpiname), fp)) {
            entity->acpiname[0] = '\0';
        }

        size_t len = strlen(entity->acpiname);
        if (len > 0 && entity->acpiname[len - 1] == '\n') {
            entity->acpiname[len - 1] = '\0';
        }

        fclose(fp);
    }
    LOG1("name %s devname %s acpiname %s", entity->info.name, entity->devname,
         entity->acpiname);

    return 0;
}

void MediaControl::dumpPadDesc(media_pad_desc* pads, const int padsCount, const char* name) {
    for (int i = 0; i < padsCount; i++) {
        LOGI("Dump %s Pad desc %d", name == nullptr ? "" : name, i);
        LOGI("entity: %d", pads[i].entity);
        LOGI("index: %d", pads[i].index);
        LOGI("flags: %d", pads[i].flags);
        LOGI("reserved[0]: %d", pads[i].reserved[0]);
        LOGI("reserved[1]: %d", pads[i].reserved[1]);
    }
}

void MediaControl::dumpLinkDesc(media_link_desc* links, const int linksCount) {
    for (int i = 0; i < linksCount; i++) {
        LOGI("Dump Link desc %d", i);
        MediaEntity* sourceEntity = getEntityById(links[i].source.entity);
        MediaEntity* sinkEntity = getEntityById(links[i].sink.entity);

        dumpPadDesc(&links[i].source, 1, sourceEntity->info.name);
        dumpPadDesc(&links[i].sink, 1, sinkEntity->info.name);
        LOGI("flags: %d", links[i].flags);
        LOGI("reserved[0]: %d", links[i].reserved[0]);
        LOGI("reserved[1]: %d", links[i].reserved[1]);
    }
}

int MediaControl::enumLinks(int fd) {
    int ret = 0;

    SysCall* sc = SysCall::getInstance();

    for (auto& entity : mEntities) {
        media_links_enum links;
        uint32_t i;

        links.entity = entity.info.id;
        links.pads = new media_pad_desc[entity.info.pads];
        memset(links.pads, 0, sizeof(struct media_pad_desc) * entity.info.pads);
        links.links = new media_link_desc[entity.info.links];
        memset(links.links, 0, sizeof(struct media_link_desc) * entity.info.links);

        if (sc->ioctl(fd, MEDIA_IOC_ENUM_LINKS, &links) < 0) {
            ret = -errno;
            LOG1("Unable to enumerate pads and links (%s).", strerror(errno));
            delete[] links.pads;
            delete[] links.links;
            return ret;
        }

        if (Log::isDumpMediaInfo()) {
            LOG1("entity %d", links.entity);
            dumpPadDesc(links.pads, entity.info.pads);
            dumpLinkDesc(links.links, entity.info.links);
        }

        for (i = 0; i < entity.info.pads; ++i) {
            entity.pads[i].entity = getEntityById(entity.info.id);
            entity.pads[i].index = links.pads[i].index;
            entity.pads[i].flags = links.pads[i].flags;
        }

        for (i = 0; i < entity.info.links; ++i) {
            media_link_desc* link = &links.links[i];
            MediaLink* fwdlink;
            MediaLink* backlink;
            MediaEntity* source;
            MediaEntity* sink;

            source = getEntityById(link->source.entity);
            sink = getEntityById(link->sink.entity);

            if (source == nullptr || sink == nullptr) {
                LOG1("WARNING entity %u link %u src %u/%u to %u/%u is invalid!", entity.info.id, i,
                     link->source.entity, link->source.index, link->sink.entity, link->sink.index);
                ret = -EINVAL;
            } else {
                fwdlink = entityAddLink(source);
                if (fwdlink) {
                    fwdlink->source = &source->pads[link->source.index];
                    fwdlink->sink = &sink->pads[link->sink.index];
                    fwdlink->flags = link->flags;
                }

                backlink = entityAddLink(sink);
                if (backlink) {
                    backlink->source = &source->pads[link->source.index];
                    backlink->sink = &sink->pads[link->sink.index];
                    backlink->flags = link->flags;
                }

                if (fwdlink) fwdlink->twin = backlink;
                if (backlink) backlink->twin = fwdlink;
            }
        }

        delete[] links.pads;
        delete[] links.links;
    }

    return ret;
}

MediaLink* MediaControl::entityAddLink(MediaEntity* entity) {
    if (entity->numLinks >= entity->maxLinks) {
        uint32_t maxLinks = entity->maxLinks * 2;
        MediaLink* links = new MediaLink[maxLinks];

        MEMCPY_S(links, sizeof(MediaLink) * maxLinks, entity->links,
                 sizeof(MediaLink) * entity->maxLinks);
        delete[] entity->links;

        for (uint32_t i = 0; i < entity->numLinks; ++i) {
            links[i].twin->twin = &links[i];
        }

        entity->maxLinks = maxLinks;
        entity->links = links;
    }

    return &entity->links[entity->numLinks++];
}

MediaEntity* MediaControl::getEntityById(uint32_t id) {
    bool next = id & MEDIA_ENT_ID_FLAG_NEXT;

    id &= ~MEDIA_ENT_ID_FLAG_NEXT;

    for (uint32_t i = 0; i < mEntities.size(); i++) {
        if ((mEntities[i].info.id == id && !next) || (mEntities[0].info.id > id && next)) {
            return &mEntities[i];
        }
    }

    return nullptr;
}

const char* MediaControl::entitySubtype2String(unsigned type) {
    static const char* nodeTypes[] = {
        "Unknown", "V4L", "FB", "ALSA", "DVB",
    };
    static const char* subdevTypes[] = {
        "Unknown",
        "Sensor",
        "Flash",
        "Lens",
    };

    uint32_t subtype = type & MEDIA_ENT_SUBTYPE_MASK;

    switch (type & MEDIA_ENT_TYPE_MASK) {
        case MEDIA_ENT_T_DEVNODE:
            if (subtype >= ARRAY_SIZE(nodeTypes)) subtype = 0;
            return nodeTypes[subtype];

        case MEDIA_ENT_T_V4L2_SUBDEV:
            if (subtype >= ARRAY_SIZE(subdevTypes)) subtype = 0;
            return subdevTypes[subtype];
        default:
            return nodeTypes[0];
    }
}

const char* MediaControl::padType2String(unsigned flag) {
    static const struct {
        __u32 flag;
        const char* name;
    } flags[] = {
        {MEDIA_PAD_FL_SINK, "Sink"},
        {MEDIA_PAD_FL_SOURCE, "Source"},
    };

    uint32_t i;

    for (i = 0; i < ARRAY_SIZE(flags); i++) {
        if (flags[i].flag & flag) return flags[i].name;
    }

    return "Unknown";
}

void MediaControl::setMediaMcCtl(int cameraId, vector<McCtl> ctls) {
    setSensorOrientation(cameraId);

    for (auto& ctl : ctls) {
        MediaEntity* entity = getEntityById(ctl.entity);
        V4L2Subdevice* subDev = V4l2DeviceFactory::getSubDev(cameraId, entity->devname);
        LOG1("set Ctl %s [%d] cmd %s [0x%08x] value %d", ctl.entityName.c_str(), ctl.entity,
             ctl.ctlName.c_str(), ctl.ctlCmd, ctl.ctlValue);
        if (subDev->SetControl(ctl.ctlCmd, ctl.ctlValue) != OK) {
            LOGW("set Ctl %s [%d] cmd %s [0x%08x] value %d failed.", ctl.entityName.c_str(),
                 ctl.entity, ctl.ctlName.c_str(), ctl.ctlCmd, ctl.ctlValue);
        }
    }
}

int MediaControl::setMediaMcLink(vector<McLink> links) {
    for (auto& link : links) {
        int ret =
            setupLink(link.srcEntity, link.srcPad, link.sinkEntity, link.sinkPad, link.enable);
        if (ret < 0)
            LOGW("failed to setup Link %s [%d:%d] ==> %s [%d:%d] %s.", link.srcEntityName.c_str(),
                 link.srcEntity, link.srcPad, link.sinkEntityName.c_str(), link.sinkEntity,
                 link.sinkPad, link.enable ? "enable" : "disable");
        else
            LOG1("succeed to setup Link %s [%d:%d] ==> %s [%d:%d] %s.", link.srcEntityName.c_str(),
                 link.srcEntity, link.srcPad, link.sinkEntityName.c_str(), link.sinkEntity,
                 link.sinkPad, link.enable ? "enable" : "disable");
    }
    return OK;
}
// VIRTUAL_CHANNEL_S

int MediaControl::setVideoNodeFormat(const McFormat* format, int field) {
    PERF_CAMERA_ATRACE();
    MediaEntity* entity = getEntityById(format->entity);
    CheckAndLogError(!entity, -EINVAL, "@%s %s: failed to get video entity!", __func__,
                     format->entityName.c_str());
    V4L2VideoNode* device = new V4L2VideoNode(entity->devname);
    CheckAndLogError(!device, -EINVAL, "@%s %s: failed to create video device!", __func__,
                     format->entityName.c_str());

    struct v4l2_format v4l2fmt = {};
    int buffer_type;
    int ret = OK;

    ret = device->Open(O_RDWR);
    CheckAndClean(ret != OK, ret, delete device, "@%s %s: failed to open video device!",
                  __func__, format->entityName.c_str());

    int dev_caps = device->GetDeviceCaps();

    if (dev_caps & V4L2_CAP_VIDEO_CAPTURE) {
        buffer_type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    } else {
        buffer_type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    }

    v4l2fmt.type = buffer_type;
    v4l2fmt.fmt.pix_mp.field = field;

    if (V4L2_TYPE_IS_MULTIPLANAR(buffer_type)) {
        int planesNum = CameraUtils::getNumOfPlanes(format->pixelCode);
        LOG1("@%s %s: Num of planes: %d", __func__, format->entityName.c_str(), planesNum);

        v4l2fmt.fmt.pix_mp.width = format->width;
        v4l2fmt.fmt.pix_mp.height = format->height;
        v4l2fmt.fmt.pix_mp.num_planes = planesNum;
        v4l2fmt.fmt.pix_mp.pixelformat = format->pixelCode;
        for (int i = 0; i < v4l2fmt.fmt.pix_mp.num_planes; i++) {
            v4l2fmt.fmt.pix_mp.plane_fmt[i].bytesperline = format->width;
            v4l2fmt.fmt.pix_mp.plane_fmt[i].sizeimage = 0;
        }
    } else {
        v4l2fmt.fmt.pix.width = format->width;
        v4l2fmt.fmt.pix.height = format->height;
        v4l2fmt.fmt.pix.pixelformat = format->pixelCode;
        v4l2fmt.fmt.pix.bytesperline = format->width;
        v4l2fmt.fmt.pix.sizeimage = 0;
    }

    V4L2Format tmpbuf{v4l2fmt};
    ret = device->SetFormat(tmpbuf);
    delete device;
    CheckAndLogError(ret != OK, ret, "@%s %s: set v4l2 format failed ret=%d", __func__,
                     format->entityName.c_str(), ret);
    return OK;
}
// VIRTUAL_CHANNEL_E

int MediaControl::setFormat(int cameraId, const McFormat* format, int targetWidth, int targetHeight,
                            int field) {
    PERF_CAMERA_ATRACE();
    int ret;
    v4l2_mbus_framefmt mbusfmt;
    MediaEntity* entity = getEntityById(format->entity);
    CheckAndLogError(!entity, BAD_VALUE, "Get entity fail for calling getEntityById");

    MediaPad* pad = &entity->pads[format->pad];
    V4L2Subdevice* subDev = V4l2DeviceFactory::getSubDev(cameraId, entity->devname);
    LOG1("SENSORCTRLINFO: width=%d, height=%d, code=0x%x", targetWidth, targetHeight,
         format->pixelCode);

    CLEAR(mbusfmt);
    if (format->width != 0 && format->height != 0) {
        mbusfmt.width = format->width;
        mbusfmt.height = format->height;
    } else if (format->type == RESOLUTION_TARGET) {
        mbusfmt.width = targetWidth;
        mbusfmt.height = targetHeight;
    }
    mbusfmt.field = field;

    if (format->pixelCode) {
        mbusfmt.code = format->pixelCode;
    } else {
        mbusfmt.code = CameraUtils::getMBusFormat(cameraId, PlatformData::getISysFormat(cameraId));
    }
    LOG1("set format %s [%d:%d/%d] [%dx%d] [%dx%d] %s ", format->entityName.c_str(), format->entity,
         format->pad, format->stream, mbusfmt.width, mbusfmt.height, targetWidth, targetHeight,
         CameraUtils::pixelCode2String(mbusfmt.code));

    struct v4l2_subdev_format fmt = {};
    fmt.pad = format->pad;
    fmt.which = V4L2_SUBDEV_FORMAT_ACTIVE;
    fmt.format = mbusfmt;
    // VIRTUAL_CHANNEL_S
    fmt.stream = format->stream;
    // VIRTUAL_CHANNEL_E
    ret = subDev->SetFormat(fmt);
    CheckAndLogError(ret < 0, BAD_VALUE, "set format %s [%d:%d] [%dx%d] %s failed.",
                     format->entityName.c_str(), format->entity, format->pad, format->width,
                     format->height, CameraUtils::pixelCode2String(format->pixelCode));

    mbusfmt = fmt.format;

    /* If the pad is an output pad, automatically set the same format on
     * the remote subdev input pads, if any.
     */
    if (pad->flags & MEDIA_PAD_FL_SOURCE) {
        for (unsigned int i = 0; i < pad->entity->numLinks; ++i) {
            MediaLink* link = &pad->entity->links[i];

            if (!(link->flags & MEDIA_LNK_FL_ENABLED)) continue;

            if (link->source == pad && link->sink->entity->info.type == MEDIA_ENT_T_V4L2_SUBDEV) {
                auto subDev = V4l2DeviceFactory::getSubDev(cameraId, link->sink->entity->devname);

                struct v4l2_subdev_format tmt = {};
                tmt.format = mbusfmt;
                tmt.pad = link->sink->index;
                tmt.which = V4L2_SUBDEV_FORMAT_ACTIVE;
                // VIRTUAL_CHANNEL_S
                tmt.stream = format->stream;
                // VIRTUAL_CHANNEL_E
                subDev->SetFormat(tmt);
            }
        }
    }

    return 0;
}

int MediaControl::setSelection(int cameraId, const McFormat* format, int targetWidth,
                               int targetHeight) {
    PERF_CAMERA_ATRACE();
    int ret = OK;

    MediaEntity* entity = getEntityById(format->entity);
    V4L2Subdevice* subDev = V4l2DeviceFactory::getSubDev(cameraId, entity->devname);
    LOG1("<id%d> @%s, targetWidth:%d, targetHeight:%d", cameraId, __func__, targetWidth,
         targetHeight);

    if (format->top != -1 && format->left != -1 && format->width != 0 && format->height != 0) {
        struct v4l2_subdev_selection selection = {};
        selection.pad = format->pad;
        selection.which = V4L2_SUBDEV_FORMAT_ACTIVE;
        selection.target = format->selCmd;
        selection.flags = 0;
        selection.r.top = format->top;
        selection.r.left = format->left;
        selection.r.width = format->width;
        selection.r.height = format->height;

        ret = subDev->SetSelection(selection);
    } else if (format->selCmd == V4L2_SEL_TGT_CROP || format->selCmd == V4L2_SEL_TGT_COMPOSE) {
        struct v4l2_subdev_selection selection = {};
        selection.pad = format->pad;
        selection.which = V4L2_SUBDEV_FORMAT_ACTIVE;
        selection.target = format->selCmd;
        selection.flags = 0;
        selection.r.top = 0;
        selection.r.left = 0;
        selection.r.width = targetWidth;
        selection.r.height = targetHeight;

        ret = subDev->SetSelection(selection);
    } else {
        ret = BAD_VALUE;
    }

    CheckAndLogError(ret < 0, BAD_VALUE,
                     "set selection %s [%d:%d] selCmd: %d [%d, %d] [%dx%d] failed",
                     format->entityName.c_str(), format->entity, format->pad, format->selCmd,
                     format->top, format->left, format->width, format->height);

    return OK;
}
// VIRTUAL_CHANNEL_S

int MediaControl::setVideoNodesFormat(MediaCtlConf* mainMc, MediaCtlConf* commonMc, int field) {
    int ret = OK;

    for (auto& link : commonMc->links) {
        if (link.sinkEntity < 0) continue;
        MediaEntity* entity = getEntityById(link.sinkEntity);
        if (entity->info.type == MEDIA_ENT_T_V4L2_VIDEO) {
            McFormat fmt;
            fmt.entity = entity->info.id;
            fmt.width = mainMc->outputWidth;
            fmt.height = mainMc->outputHeight;
            fmt.pixelCode = mainMc->format;
            ret = setVideoNodeFormat(&fmt, field);
            CheckAndLogError(ret != OK, ret, "set %s format fail, ret:%d", entity->info.name, ret);
        }
    }

    return ret;
}
// VIRTUAL_CHANNEL_E

int MediaControl::mediaCtlSetup(int cameraId, MediaCtlConf* mc, int width, int height, int field) {
    LOG1("<id%d> %s", cameraId, __func__);

    MediaCtlConf* commonMc = mc;

// VIRTUAL_CHANNEL_S

    commonMc = (mc->mMc == nullptr ? mc : mc->mMc);

    AutoMutex lock(sLock);

    if (!commonMc->routings.empty()) {
        if (mIsMediaCtlSetup) {
            return OK;
        } else {
            mIsMediaCtlSetup = true;
        }
    }

// VIRTUAL_CHANNEL_E
    /* Setup controls in format Configuration */
    setMediaMcCtl(cameraId, commonMc->ctls);

    int ret = OK;
    // VIRTUAL_CHANNEL_S
    /* Set routing */
    for (auto& routing : commonMc->routings) {
        LOG1("<id%d> route entity:%s:", cameraId, routing.first.c_str());

        string subDeviceNodeName;
        CameraUtils::getSubDeviceName(routing.first.c_str(), subDeviceNodeName);
        if (subDeviceNodeName.empty()) continue;
        V4L2Subdevice* subDev = V4l2DeviceFactory::getSubDev(cameraId, subDeviceNodeName);

        int num = routing.second.size();
        v4l2_subdev_route* routes = new v4l2_subdev_route[num];
        CheckAndLogError(!routes, NO_MEMORY, "Failed to alloc routes");
        for (int i = 0; i < num; i++) {
            const McRoute& route = routing.second[i];
            v4l2_subdev_route r = {route.sinkPad, route.sinkStream, route.srcPad, route.srcStream,
                                   route.flag};
            LOG1("   sinkPad:%d, srcPad:%d, sinkStream:%d, srcStream:%d, flag:%d", r.sink_pad,
                 r.source_pad, r.sink_stream, r.source_stream, route.flag);

            routes[i] = r;
        }

        // When enabling routes, compare current hardware state with the desired configuration.
        // VIDIOC_SUBDEV_S_ROUTING resets all stream states on the subdev, which can disrupt
        // other processes or camera instances sharing the same subdev.  Skip SetRouting when
        // the hardware already reflects the exact routes we need.
        uint32_t numCurrentRoutes = static_cast<uint32_t>(num);
        v4l2_subdev_route* currentRoutes = new v4l2_subdev_route[numCurrentRoutes]();
        int gret = subDev->GetRouting(currentRoutes, &numCurrentRoutes);
        bool skip = (gret == 0 && numCurrentRoutes == static_cast<uint32_t>(num));
        for (int i = 0; i < num && skip; i++) {
            bool found = false;
            for (uint32_t j = 0; j < numCurrentRoutes; j++) {
                if (routes[i].sink_pad == currentRoutes[j].sink_pad &&
                    routes[i].sink_stream == currentRoutes[j].sink_stream &&
                    routes[i].source_pad == currentRoutes[j].source_pad &&
                    routes[i].source_stream == currentRoutes[j].source_stream &&
                    routes[i].flags == currentRoutes[j].flags) {
                    found = true;
                    break;
                }
            }
            if (!found) skip = false;
        }
        delete[] currentRoutes;
        if (skip) {
            LOG1("<id%d> Routes already match for entity:%s, skipping SetRouting", cameraId,
                 routing.first.c_str());
            delete[] routes;
            continue;
        }

        ret = subDev->SetRouting(routes, num);
        delete[] routes;
        CheckAndLogError(ret != 0, ret, "setRouting fail, ret:%d", ret);
    }
    // VIRTUAL_CHANNEL_E

    /* Set format & selection in format Configuration */
    for (auto& fmt : commonMc->formats) {
        if (fmt.formatType == FC_FORMAT) {
            setFormat(cameraId, &fmt, width, height, field);
        } else if (fmt.formatType == FC_SELECTION) {
            setSelection(cameraId, &fmt, width, height);
        }
    }
// VIRTUAL_CHANNEL_S

    ret = setVideoNodesFormat(mc, commonMc, field);
    if (ret != OK)
        return ret;
// VIRTUAL_CHANNEL_E

    MediaEntity* ivsc = getEntityByName(ivscName.c_str());
    if (ivsc) {
        for (uint32_t i = 0; i < ivsc->numLinks; ++i) {
            if (ivsc->links[i].sink->entity == ivsc) {
                MediaEntity* sensor = ivsc->links[i].source->entity;
                int sensor_entity_id = sensor->info.id;
                LOG1("@%s, found %s -> %s", __func__, sensor->info.name, ivscName.c_str());
                for (McLink& link : commonMc->links) {
                    if (link.srcEntity == sensor_entity_id) {
                        LOG1("@%s, skip %s, link %s -> %s", __func__, link.srcEntityName.c_str(),
                             ivscName.c_str(), link.sinkEntityName.c_str());
                        link.srcEntity = ivsc->info.id;
                        link.srcEntityName = ivscName;
                        for (uint32_t j = 0; j < ivsc->info.pads; ++j) {
                            if (ivsc->pads[j].flags & MEDIA_PAD_FL_SOURCE) {
                                link.srcPad = j;
                                break;
                            }
                        }
                        break;
                    }
                }
                break;
            }
        }
    }

    /* Set link in format Configuration */
    ret = setMediaMcLink(commonMc->links);
    CheckAndLogError(ret != OK, ret, "set MediaCtlConf McLink failed: ret = %d", ret);

    // DUMP_ENTITY_TOPOLOGY_S
    dumpEntityTopology();
    // DUMP_ENTITY_TOPOLOGY_E

    return OK;
}

int MediaControl::getVCMI2CAddr(const char* vcmName, string* vcmI2CAddr) {
    CheckAndLogError(!vcmI2CAddr, BAD_VALUE, "vcmI2CAddr is nullptr");
    CheckAndLogError(!vcmName, BAD_VALUE, "vcmName is nullptr");

    for (auto& entity : mEntities) {
        if (strncmp(entity.info.name, vcmName, strlen(vcmName)) == 0) {
            *vcmI2CAddr = entity.info.name;
            LOG1("%s, vcm addr name %s", __func__, entity.info.name);
            return OK;
        }
    }

    return NAME_NOT_FOUND;
}

void MediaControl::mediaCtlClear(int cameraId, MediaCtlConf* mc) {
    LOG1("<id%d> %s", cameraId, __func__);

    // VIRTUAL_CHANNEL_S
    /* Do not disable routes on close.  VIDIOC_SUBDEV_S_ROUTING resets stream states, so
     * clearing routes here would disrupt other processes or camera instances that share the
     * same subdev and are still streaming.  Routes are left active on the hardware; the next
     * open() will skip SetRouting if the routes already match (see setRouting).
     * Remove the receiver from the in-process tracking set so that a subsequent open() in
     * this process re-evaluates the full setup (formats, links), even though SetRouting itself
     * will be skipped when routes are still correctly configured.
     */
    // VIRTUAL_CHANNEL_E
}

// This function must be called after enumEntities().
int MediaControl::getLensName(string* lensName) {
    CheckAndLogError(!lensName, UNKNOWN_ERROR, "lensName is nullptr");

    for (auto& entity : mEntities) {
        if (entity.info.type == MEDIA_ENT_T_V4L2_SUBDEV_LENS) {
            *lensName = entity.info.name;
            return OK;
        }
    }

    return UNKNOWN_ERROR;
}

// PRIVACY_MODE_S
int MediaControl::getPrivacyDeviceName(std::string* name) {
    CheckAndLogError(!name, UNKNOWN_ERROR, "nullptr input");
    MediaEntity* ivsc = getEntityByName(ivscName.c_str());

    if (!ivsc) {
        return BAD_VALUE;
    }
    name->assign(ivsc->devname);
    return OK;
}
// PRIVACY_MODE_E

bool MediaControl::isMediaSourceEntity(const MediaEntity* entity) {
    if (nullptr == entity) return false;
    auto n_pads = entity->info.pads;

    for (auto i = 0; i < n_pads; ++i) {
        // If any sink pad in an entity, it's not the source entity
        if (entity->pads[i].flags & MEDIA_PAD_FL_SINK) return false;
    }

    return true;
}

bool MediaControl::checkHasSource(const MediaEntity* sink, const std::string& source) {
    for (unsigned int i = 0; i < sink->numLinks; ++i) {
        if (sink->links[i].sink->entity == sink) {
            // links[i] is the link to sink entity
            // pre is the link's source entity
            MediaEntity* pre = sink->links[i].source->entity;
            if (isMediaSourceEntity(pre)) {
                // if pre is pure source, return compare name result
                if (strncmp(source.c_str(), pre->info.name, source.length()) == 0) return true;
            } else {
                // if pre is not pure source, search recursively
                if (checkHasSource(pre, source)) return true;
            }
        }
    }

    return false;
}

// This function must be called after enumEntities().
bool MediaControl::checkAvailableSensor(const std::string& sensorEntityName) {
    LOG1("@%s, sensorEntityName:%s", __func__, sensorEntityName.c_str());
    for (auto& entity : mEntities) {
        if (strncmp(sensorEntityName.c_str(), entity.info.name, sensorEntityName.length()) == 0) {
            return true;
        }
    }
    return false;
}

// This function must be called after enumEntities().
bool MediaControl::checkAvailableSensor(const std::string& sensorEntityName,
                                        const std::string& sinkEntityName) {
    LOG1("@%s, sensorEntityName:%s, sinkEntityName:%s", __func__, sensorEntityName.c_str(),
         sinkEntityName.c_str());

    // Check if any sensor starts with sensorEntityName connects to
    // sinkEntityName, which is IPU CSI port
    std::string sensorEntityNameTmp = sensorEntityName + " ";
    for (auto& entity : mEntities) {
        if (strcmp(sinkEntityName.c_str(), entity.info.name) == 0) {
            // Got the correct IPU CSI port, check its source
            return checkHasSource(&entity, sensorEntityNameTmp);
        }
    }

    return false;
}

// This function must be called after enumEntities().
int MediaControl::getI2CBusAddress(const string& sensorEntityName, const string& sinkEntityName,
                                   string* i2cBus) {
    LOG1("@%s, sensorEntityName:%s, sinkEntityName:%s", __func__, sensorEntityName.c_str(),
         sinkEntityName.c_str());
    CheckAndLogError(!i2cBus, UNKNOWN_ERROR, "i2cBus is nullptr");

    for (auto& entity : mEntities) {
        int linksCount = entity.info.links;
        MediaLink* links = entity.links;
        char* entityName = nullptr;
        size_t sensorEntityNameLen = sensorEntityName.length();
        for (int i = 0; i < linksCount; i++) {
            if (strcmp(links[i].sink->entity->info.name, sinkEntityName.c_str()) == 0) {
                entityName = entity.info.name;
                if (strcmp(entityName, ivscName.c_str()) == 0) {
                    return getI2CBusAddress(sensorEntityName, ivscName, i2cBus);
                }
                break;
            }
        }

        // entityName example: "imx319 10-0010", sensorEntityName example: "imx319"
        if (entityName && (strlen(entityName) > (sensorEntityNameLen + 1))) {
            *i2cBus = entityName + sensorEntityNameLen + 1;
            LOG1("i2cBus is %s", i2cBus->c_str());
            return OK;
        }
    }

    return UNKNOWN_ERROR;
}

// DUMP_ENTITY_TOPOLOGY_S
void MediaControl::dumpTopologyDot() {
    printf("digraph board {\n");
    printf("\trankdir=TB\n");

    for (auto& entity : mEntities) {
        const media_entity_desc* info = &entity.info;
        const char* devname = (entity.devname[0] ? entity.devname : nullptr);
        uint32_t numLinks = entity.numLinks;
        uint32_t npads;
        UNUSED(npads);

        switch (info->type & MEDIA_ENT_TYPE_MASK) {
            case MEDIA_ENT_T_DEVNODE:
                // Although printf actually can print NULL pointer, but make check
                // to make KW happy.
                if (devname)
                    printf("\tn%08x [label=\"%s\\n%s\", shape=box, style=filled, "
                           "fillcolor=yellow]\n",
                           info->id, info->name, devname);
                break;

            case MEDIA_ENT_T_V4L2_SUBDEV:
                printf("\tn%08x [label=\"{{", info->id);

                for (int i = 0, npads = 0; i < info->pads; ++i) {
                    MediaPad* pad = entity.pads + i;

                    if (!(pad->flags & MEDIA_PAD_FL_SINK)) continue;

                    printf("%s<port%d> %d", npads ? " | " : "", i, i);
                    npads++;
                }

                printf("} | %s", info->name);
                if (devname) printf("\\n%s", devname);
                printf(" | {");

                for (int i = 0, npads = 0; i < info->pads; ++i) {
                    MediaPad* pad = entity.pads + i;

                    if (!(pad->flags & MEDIA_PAD_FL_SOURCE)) continue;

                    printf("%s<port%d> %d", npads ? " | " : "", i, i);
                    npads++;
                }

                printf("}}\", shape=Mrecord, style=filled, fillcolor=green]\n");
                break;

            default:
                continue;
        }

        for (uint32_t i = 0; i < numLinks; i++) {
            MediaLink* link = entity.links + i;
            MediaPad* source = link->source;
            MediaPad* sink = link->sink;

            /*Only print the forward links of the entity*/
            if (source->entity != &entity) continue;

            printf("\tn%08x", source->entity->info.id);
            if ((source->entity->info.type & MEDIA_ENT_TYPE_MASK) == MEDIA_ENT_T_V4L2_SUBDEV)
                printf(":port%u", source->index);
            printf(" -> ");
            printf("n%08x", sink->entity->info.id);
            if ((sink->entity->info.type & MEDIA_ENT_TYPE_MASK) == MEDIA_ENT_T_V4L2_SUBDEV)
                printf(":port%u", sink->index);

            if (link->flags & MEDIA_LNK_FL_IMMUTABLE)
                printf(" [style=bold]");
            else if (!(link->flags & MEDIA_LNK_FL_ENABLED))
                printf(" [style=dashed]");
            printf("\n");
        }
    }

    printf("}\n");
}

void MediaControl::dumpTopologyText() {
    static const struct {
        __u32 flag;
        const char* name;
    } link_flags[] = {
        {MEDIA_LNK_FL_ENABLED, "ENABLED"},
        {MEDIA_LNK_FL_IMMUTABLE, "IMMUTABLE"},
        {MEDIA_LNK_FL_DYNAMIC, "DYNAMIC"},
    };

    printf("Device topology\n");

    for (auto& entity : mEntities) {
        const media_entity_desc* info = &entity.info;
        const char* devname = (entity.devname[0] ? entity.devname : nullptr);
        uint32_t numLinks = entity.numLinks;

        uint32_t padding = printf("- entity %u: ", info->id);
        printf("%s (%u pad%s, %u link%s)\n", info->name, info->pads, info->pads > 1 ? "s" : "",
               numLinks, numLinks > 1 ? "s" : "");
        printf("%*ctype %s subtype %s flags %x\n", padding, ' ', padType2String(info->type),
               entitySubtype2String(info->type), info->flags);
        if (devname) printf("%*cdevice node name %s\n", padding, ' ', devname);

        for (int i = 0; i < info->pads; i++) {
            MediaPad* pad = entity.pads + i;

            printf("\tpad%d: %s\n", i, padType2String(pad->flags));

            /*
             *if ((info->type & MEDIA_ENT_TYPE_MASK) == MEDIA_ENT_T_V4L2_SUBDEV)
             *v4l2_subdev_print_format(entity, i, V4L2_SUBDEV_FORMAT_ACTIVE);
             */
            for (uint32_t j = 0; j < numLinks; j++) {
                MediaLink* link = entity.links + j;
                MediaPad* source = link->source;
                MediaPad* sink = link->sink;
                bool first = true;

                if (source->entity == &entity && source->index == j)
                    printf("\t\t-> \"%s\":%u [", sink->entity->info.name, sink->index);
                else if (sink->entity == &entity && sink->index == j)
                    printf("\t\t<- \"%s\":%u [", source->entity->info.name, source->index);
                else
                    continue;

                for (uint32_t k = 0; k < ARRAY_SIZE(link_flags); k++) {
                    if (!(link->flags & link_flags[k].flag)) continue;
                    if (!first) printf(",");
                    printf("%s", link_flags[k].name);
                    first = false;
                }

                printf("]\n");
            }
        }
        printf("\n");
    }
}

void MediaControl::dumpEntityTopology(bool dot) {
    if (Log::isDumpMediaTopo()) {
        if (dot)
            dumpTopologyDot();
        else
            dumpTopologyText();
    }
}
// DUMP_ENTITY_TOPOLOGY_E

void MediaControl::setSensorOrientation(int cameraId) {
    int orientation = icamera::PlatformData::getSensorOrientation(cameraId);

    if (orientation != ORIENTATION_180) {
        LOG1("@%s, orientation %d do not supported currently", __func__, orientation);
        return;
    }

    std::string subDevName;
    PlatformData::getDevNameByType(cameraId, VIDEO_PIXEL_ARRAY, subDevName);
    LOG1("@%s, sub-dev name is %s", __func__, subDevName.c_str());
    V4L2Subdevice* subDev = V4l2DeviceFactory::getSubDev(cameraId, subDevName);
    if ((subDev->SetControl(V4L2_CID_HFLIP, 1) == OK) &&
        (subDev->SetControl(V4L2_CID_VFLIP, 1) == OK)) {
        LOG1("@%s, IOCTL V4L2_CID_HFLIP/VFLIP OK", __func__);
    } else {
        LOGE("Cannot set sensor orientation to %d.", orientation);
    }
}

}  // namespace icamera
