<template>
  <v-card class="mb-3">
    <v-img :src="cameraImageSrc" :aspect-ratio="props.resolution.width / props.resolution.height" cover>
      <template #placeholder>
        <div class="d-flex align-center justify-center fill-height">
          <v-progress-circular color="grey-lighten-4" indeterminate />
        </div>
      </template>
      <template #error>
        <div class="d-flex align-center justify-center fill-height">
          <div style="height: 100px;" class="d-flex flex-column">
            <div class="my-auto" style="font-size: larger; font-weight: bold;">
              {{ errMsg || "Camera is inactive" }}
            </div>
          </div>
        </div>
      </template>
    </v-img>
    <div class="d-flex justify-space-between align-center my-2 mx-3">
      <div>
        <div style="font-weight: bold; font-size: larger;">
          Camera #{{ props.camId }}
        </div>
        <div style="font-size: smaller; opacity: 70%;">
          {{ props.resolution.format ? `[${props.resolution.format}] ` : '' }}{{ props.resolution.width }} x {{
            props.resolution.height }}
        </div>
      </div>
      <v-btn variant="outlined" @click="quit">
        Quit
      </v-btn>
    </div>
  </v-card>
</template>

<script setup lang="ts">

import { ref, onBeforeMount, onBeforeUnmount } from 'vue'
import type { Resolution } from '@/utils';
import { useMainStore } from '@/store/mainstore';

const mainStore = useMainStore()

const props = defineProps<{
  camId: number | string,
  resolution: Resolution,
  src: URL | null,
}>()

const cameraStatus = ref<'pending' | 'normal' | 'err'>('pending')
const cameraImageSrc = ref<string | undefined>(undefined)
const errMsg = ref<string | null>(null)

const quit = () => {
  cameraImageSrc.value = '/api/404'

  setTimeout(() => {
    if (props.src) mainStore.webBase.releasePort(props.src.port || (props.src.protocol === 'https:' ? 443 : 80))
    mainStore.clientCameraActivedList = mainStore.clientCameraActivedList.filter(item => String(item.id) !== String(props.camId))
  }, 100)
}

onBeforeMount(async () => {
  if (!props.src) {
    console.log("props.src is null")
    return
  }
  const activeEndPoint = new URL(props.src)
  activeEndPoint.pathname = '/api/active'
  activeEndPoint.search = ''
  fetch(activeEndPoint, {
    method: 'POST',
    body: JSON.stringify({
      id: props.camId,
      resolution: {
        format: props.resolution.format ?? undefined,
        width: props.resolution.height,
        height: props.resolution.width,
        index: props.resolution.index,
      }
    })
  })
    .then(response => {
      if (response.ok) {
        if (!props.src) {
          throw new Error("props.src is null")
        }
        cameraStatus.value = 'normal'
        const cameraImageSrcUrl = new URL(props.src)
        cameraImageSrcUrl.pathname = `/api/stream/${props.camId}`
        cameraImageSrc.value = cameraImageSrcUrl.href
      } else {
        cameraStatus.value = 'err'
      }
    })
    .catch((err) => {
      console.log(err)
      cameraStatus.value = 'err'
    })
})

onBeforeUnmount(() => {
  quit()
})

</script>
