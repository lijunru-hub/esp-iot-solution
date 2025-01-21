import type { MockHandler } from 'vite-plugin-mock-server'

const open_limit = 3;

const cameras = [
  {
    id: "1",
    resolutions: [
      {height: 200, width: 200, index: 1},
      {height: 300, width: 300, index: 2},
    ]
  },{
    id: "2",
    resolutions: [
      {height: 1024, width: 768, index: 1},
      {height: 1280, width: 720, index: 2},
    ]
  }
]

const activited = [
  {
    id: "1",
    resolution: {height: 200, width: 200, index: 1},
    // src: "https://samplelib.com/lib/preview/jpeg/sample-birch-400x300.jpg"
  }
]


export default (): MockHandler[] => [
  {
    pattern: '/api/cameras',
    method: 'GET',
    handle: (req, res) => {
      res.setHeader('Content-Type', 'application/json')
      res.end(JSON.stringify({
        limit: open_limit,
        cameras,
        activited
      }))
    }
  }, {
    pattern: '/api/active',
    method: 'POST',
    handle: (req, res) => {
      res.setHeader('Content-Type', 'application/json')
      req.on('data', (bodyString: string) => { 
        try {
          const body = JSON.parse(bodyString)
          if (activited.find(item => item.id === body.id)) {
            res.end(
              JSON.stringify({ 
                code: 501,
                err: 'Opened' 
              })
            )
          } else if (cameras.find(item => (item.id === body.id && item.resolutions.some(item => item.height === body.resolution?.height && item.width === body.resolution?.width)))) {
            activited.push({
              id: body.id,
              resolution: body.resolution,
              // src: "https://samplelib.com/lib/preview/jpeg/sample-birch-400x300.jpg"
            })
            res.end(
              JSON.stringify({ 
                code: 200,
                err: '',
                result: {
                  id: body.id, 
                  resolution: body.resolution,
                  // src: "https://samplelib.com/lib/preview/jpeg/sample-birch-400x300.jpg"
                }
              })
            )
          } else {
            res.end(
              JSON.stringify({ 
                code: 502,
                err: 'Unsup' 
              })
            )
          }
        } catch {
          res.statusCode = 500
          res.end(
            JSON.stringify({ 
              code: 500,
              err: 'Cannot parse post body!' 
            })
          )
        }
      })
    }
  }, {
    pattern: '/api/stop',
    method: 'POST',
    handle: (req, res) => {
      res.setHeader('Content-Type', 'application/json')
      req.on('data', (bodyString: string) => {
        try {
          const body = JSON.parse(bodyString)
          const index = activited.findIndex(item => item.id === body.id)
          if (index !== -1) {
            activited.splice(index, 1)
          }
          res.end(
            JSON.stringify({ 
              code: 200,
              err: 'OK!' 
            })
          )
        } catch {
          res.statusCode = 500
          res.end(
            JSON.stringify({ 
              code: 500,
              err: 'Cannot parse post body!' 
            })
          )
        }
      })
    }
  }, {
    pattern: '/api/stream/*',
    method: 'GET',
    handle: (req, res) => {
      res.statusCode = 302
      res.setHeaders(new Headers({Location: 'https://samplelib.com/lib/preview/jpeg/sample-birch-400x300.jpg'}))
      res.end()
    }
  }
]