<template>
  <v-container max-width="600">
    <v-card
      v-for="(item, index) of cameraActivedListClient"
      :key="index"
      class="mb-3"
    >
      <div
        v-if="item.status === 'closed'"
        class="d-flex align-center justify-center fill-height"
      >
        <div
          v-if="item.status === 'closed'"
          style="height: 100px;"
          class="d-flex flex-column"
        >
          <div
            class="my-auto"
            style="font-size: larger; font-weight: bold;"
          >
            {{ item.err || "Camera is inactive" }}
          </div>
        </div>
      </div>
      <v-img 
        v-if="(item.status === 'open' || item.status === 'pending') && (!(item.resolution.format) || (['MJPEG', 'JPEG'].includes(item.resolution.format)))"
        :src="item.src?.href || undefined" 
        :aspect-ratio="item.resolution.width / item.resolution.height"
        cover
      >
        <template #error>
          <div class="d-flex align-center justify-center fill-height">
            <v-progress-circular
              color="grey-lighten-4"
              indeterminate
            />
          </div>
        </template>
      </v-img>
      <div class="d-flex justify-space-between align-center my-2 mx-3">
        <div>
          <div style="font-weight: bold; font-size: larger;">
            Camera #{{ item.id }}
          </div>
          <div style="font-size: smaller; opacity: 70%;">
            {{ item.resolution.format ? `[${item.resolution.format}] ` : '' }}{{ item.resolution.width }} x {{ item.resolution.height }} 
          </div>
        </div>
        <v-btn
          variant="outlined"
          @click="() => stopACam(item)"
        >
          Close
        </v-btn>
      </div>
    </v-card>

    <v-card v-if="cameraNumLimit > cameraActivedListClient.length">
      <template #title>
        <div style="text-align: center;">
          Add Camera
        </div>
      </template>
      <template #text>
        <v-select
          v-model="formInputCamera"
          :items="cameraOptions"
          label="Select a Camera"
          density="comfortable"
          variant="outlined"
          item-title="id"
          return-object
        />
        <v-select
          v-model="formInputRes"
          :items="formInputCamera?.resolutions || []"
          label="Select its resolution"
          density="comfortable"
          variant="outlined"
          :item-props="item => ({title: `[${item.format ?? 'Unknown'}] ${item.width} x ${item.height}`})"
          return-object
        />
        <v-btn 
          block
          variant="outlined"
          color="primary"
          :disabled="!formInputCamera || !formInputRes"
          @click="addCamera"
        >
          Add
        </v-btn>
      </template>
    </v-card>
  </v-container>

  <v-dialog
    v-model="webRequestErr"
    persistent
  >
    <div
      class="mx-auto my-auto"
      style="text-align: center; font-size: large;"
    >
      Web Request Error <br>
      Please Refresh This Page
    </div>
  </v-dialog>
</template>

<script lang="ts" setup>
  import { ref } from 'vue';

  import type { Resolution, Camera, CameraActived } from '@/utils'
  import { CameraActivedClient, WebBase } from '@/utils'

  let updateInterval: ReturnType<typeof setInterval> | null = null
  const webRequestErr = ref<boolean>(false)
  const cameraNumLimit = ref<number>(1)
  const cameraList = ref<Array<Camera>>([])
  const cameraActivedListServer = ref<CameraActived[]>([])
  const cameraActivedListClient = ref<CameraActivedClient[]>([])
  const cameraOptions = ref<Camera[]>([])
  const formInputCamera = ref<Camera|null>(null)
  const formInputRes = ref<Resolution|null>(null)

  const webBase = new WebBase(new URL(location.href))

  const stopACam = async (cam: CameraActivedClient) => {
    cam.stop()
    
    if (cam.src) {
      const port = cam.src.port === '' ? (cam.src.protocol === 'https:' ? 443 : 80) : cam.src.port
      webBase.releasePort(port)
    }
    const index = cameraActivedListClient.value.findIndex(item => item.id === cam.id)
    if (index >= 0) cameraActivedListClient.value.splice(index, 1)
  }

  const addCamera = async () => {
    const newCameraStreamUrl = webBase.getAvailableUrl('/api/stream')

    if (!newCameraStreamUrl) {
      console.log("Err! No port available!")
      return
    }

    if (cameraActivedListClient.value.find(item => item.id === formInputCamera.value?.id)) {
    const index = cameraActivedListClient.value.findIndex(item => item.id === formInputCamera.value?.id)
      if (index >= 0) cameraActivedListClient.value.splice(index, 1)
    }
    if (formInputCamera.value && formInputRes.value && formInputCamera.value.resolutions.some(item => item.height ===  formInputRes.value?.height && item.width === formInputRes.value.width)) {
      const newCamera = new CameraActivedClient(formInputCamera.value.id, formInputRes.value, newCameraStreamUrl , "open")
      cameraActivedListClient.value.push(newCamera)
      newCamera.open()
    } else {
      console.log("null error")
    }
  }

  const fetchCameraData = async () => {
    const cameraDataUrl = webBase.getAvailableUrl('/api/cameras', true)

    if (cameraActivedListClient.value.length >= cameraNumLimit.value || !cameraDataUrl) {
      return
    }

    try {
      const response = await fetch(cameraDataUrl)
      const rjson = await response.json()

      cameraList.value = rjson.cameras || []
      cameraNumLimit.value = typeof rjson.limit === 'number' ? rjson.limit : cameraNumLimit.value
      cameraActivedListServer.value = rjson.activited || []

      syncCameraStatus()
      updateCameraOptions()
    } catch (error) {
      webRequestErr.value = true
      if (updateInterval) clearInterval(updateInterval)
      console.error(error)
    }
  }

  const syncCameraStatus = () => {
    // biome-ignore lint/complexity/noForEach: use forEach
    cameraActivedListClient.value.forEach(clientCamera => {

      const serverCamera = cameraActivedListServer.value.find(item => item.id === clientCamera.id)
      if (serverCamera) {
        clientCamera.status = 'open'
        clientCamera.resolution = serverCamera.resolution
      } else if(clientCamera.status !== 'pending') {
        clientCamera.status = 'closed'
      }
    })
  }

  const updateCameraOptions = () => {
    const newCameraOptions: Camera[] = []
    let findSelectCameraId = false
    let findSelectCameraRes = false

    // biome-ignore lint/complexity/noForEach: use forEach
    cameraList.value.forEach(camera => {
      const activeServerCamera = cameraActivedListServer.value.find(item => item.id === camera.id)
      const isClientActive = cameraActivedListClient.value.some(item => item.status === 'open' && item.id === camera.id)

      if (!isClientActive) {
        if (activeServerCamera) {
          newCameraOptions.push({
            id: activeServerCamera.id,
            resolutions: [activeServerCamera.resolution],
          })
        } else {
          newCameraOptions.push(camera)
        }
        
        if (camera.id === formInputCamera.value?.id) {
          findSelectCameraId = true
          findSelectCameraRes = formInputRes.value
            ? camera.resolutions.some(res => res.width === formInputRes.value?.width && res.height === formInputRes.value?.height)
            : true
        }
      }
    })

    cameraOptions.value = newCameraOptions
    if (!findSelectCameraId) formInputCamera.value = null
    else if (!findSelectCameraRes) formInputRes.value = null
  }
  
  onBeforeMount(() => {
    updateInterval = setInterval(fetchCameraData, 1000)
  })

  onBeforeUnmount(() => {
    if (updateInterval) {
      clearInterval(updateInterval)
    }
  })

  watch(formInputCamera, () => {
    formInputRes.value = null
  })
</script>
