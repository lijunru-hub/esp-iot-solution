export interface Resolution {
  width: number;
  height: number;
  index: number;
}

export interface Camera {
  id: string | number;
  resolutions: Resolution[];
  // src?: string | null;
}

export interface CameraActived {
  id: string | number;
  resolution: Resolution;
  src: string | null;
}

export class CameraActivedClient implements CameraActived {
  public readonly id: string | number;
  public resolution: Resolution;
  public src: string | null;
  public status: "open" | "closed" = "open";
  public err: string | null = null;

  constructor(
    id: string | number,
    resolution: Resolution,
    status?: "open" | "closed"
  ) {
    this.id = id;
    this.resolution = resolution;
    this.src = `/api/stream/${id}`
    this.status = status || "open"
  }

  public open = async () => {
    this.status = "open";
    try {
      const response = await fetch("/api/active", {
        method: "POST",
        body: JSON.stringify({ id: this.id, resolution: this.resolution }),
      });

      const rjson = await response.json();

      if (rjson?.code !== 200) {
        this.err = "Something Error" + (rjson?.err ? "/n" + rjson?.err : "");
        throw new Error(`Error (${rjson?.code || -1}) ${rjson?.err}`);
      }
    } catch (error) {
      this.err = this.err || "Please try again";
      this.status = 'closed'
      console.log(error);
    }
  };

  async stop() {
    this.status = "closed";
    try {
      const response = await fetch("/api/stop", {
        method: "POST",
        body: JSON.stringify({ id: this.id }),
      });
      const rjson = await response.json()
      if (rjson?.code !== 200) {
        throw new Error('Error!' + (rjson?.err ? ('/n' + rjson.err) : ''))
      }
    } catch (error) {
      console.log(error);
      this.err = error instanceof Error ? error.message : String(error)
      return false
    }
    return true;
  };
}
