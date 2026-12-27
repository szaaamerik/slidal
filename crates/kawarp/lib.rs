use i_slint_core::api::{GraphicsAPI, RenderingState};
use i_slint_core::graphics::{Image, wgpu_30::wgpu};
use i_slint_core::window::{WindowAdapter, ffi::WindowAdapterRcOpaque};
use std::prelude::rust_2024::*;
use std::{
    cell::{OnceCell, RefCell},
    rc::Rc,
};
use wgpu::{Device, Queue, RenderPipeline, TextureFormat, TextureUsages, TextureView};

#[derive(Default)]
struct State {
    gpu: Option<(Device, Queue)>,
    renderer: Option<Renderer>,
}

type Context = Rc<RefCell<State>>;

#[unsafe(no_mangle)]
unsafe extern "C" fn slidal_kawarp_new(window: *const WindowAdapterRcOpaque) -> *mut Context {
    let adapter = unsafe { &*window.cast::<Rc<dyn WindowAdapter>>() };
    let context = Context::default();
    let weak = Rc::downgrade(&context);
    let result = adapter.window().set_rendering_notifier(move |state, api| {
        let Some(context) = weak.upgrade() else {
            return;
        };
        match (state, api) {
            (RenderingState::RenderingSetup, GraphicsAPI::WGPU30 { device, queue, .. }) => {
                context.borrow_mut().gpu = Some((device.clone(), queue.clone()));
            }
            (RenderingState::RenderingTeardown, _) => *context.borrow_mut() = State::default(),
            _ => {}
        }
    });
    if result.is_err() {
        return std::ptr::null_mut();
    }
    Box::into_raw(Box::new(context))
}

#[unsafe(no_mangle)]
unsafe extern "C" fn slidal_kawarp_drop(context: *mut Context) {
    drop(unsafe { Box::from_raw(context) });
}

#[unsafe(no_mangle)]
extern "C" fn slidal_kawarp_reset(context: &Context) {
    if let Some(renderer) = context.borrow_mut().renderer.as_mut() {
        renderer.wave_group = None;
        renderer.cover = None;
        renderer.cover_output = None;
        renderer.previous = None;
        renderer.current = None;
        renderer.output = None;
    }
}

#[repr(C)]
struct Frame {
    progress: f32,
    elapsed: f32,
    clock: f32,
    width: u32,
    height: u32,
    cover_size: u32,
}

#[unsafe(no_mangle)]
extern "C" fn slidal_kawarp_render(
    context: &Context,
    previous: &Image,
    current: &Image,
    outgoing: &Image,
    shown: &Image,
    frame: &Frame,
    output: &mut Image,
    cover: &mut Image,
) -> bool {
    let Ok(mut state) = context.try_borrow_mut() else {
        return false;
    };
    let State {
        gpu: Some((device, queue)),
        renderer,
    } = &mut *state
    else {
        return false;
    };
    let limit = device.limits().max_texture_dimension_2d;
    if frame.width == 0 || frame.height == 0 || frame.width.max(frame.height) > limit {
        return false;
    }
    let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        renderer
            .get_or_insert_with(|| Renderer::new(device, queue))
            .render(previous, current, outgoing, shown, frame)
    }));
    match result {
        Ok(Some((image, wave))) => {
            if let Some(wave) = wave {
                *cover = wave;
            }
            *output = image;
            true
        }
        Ok(None) => false,
        Err(_) => {
            *state = State::default();
            false
        }
    }
}

const GRID: u16 = 64;
const INDEX_COUNT: u32 = GRID as u32 * GRID as u32 * 6;

fn grid_indices(device: &Device) -> wgpu::Buffer {
    use wgpu::util::DeviceExt;
    let mut bytes = Vec::with_capacity(INDEX_COUNT as usize * 2);
    for y in 0..GRID {
        for x in 0..GRID {
            let top = y * (GRID + 1) + x;
            let bottom = top + GRID + 1;
            for index in [top, top + 1, bottom, bottom, top + 1, bottom + 1] {
                bytes.extend_from_slice(&index.to_ne_bytes());
            }
        }
    }
    device.create_buffer_init(&wgpu::util::BufferInitDescriptor {
        label: Some("Kawarp grid"),
        contents: &bytes,
        usage: wgpu::BufferUsages::INDEX,
    })
}

const BLUR: u32 = 128;
const HDR: TextureFormat = TextureFormat::Rgba16Float;
const OUTPUT: TextureFormat = TextureFormat::Rgba8Unorm;

struct Album {
    image: Image,
    artwork: TextureView,
    blurred: TextureView,
    warp_group: wgpu::BindGroup,
    brightness: f32,
}

struct Cover {
    from: Image,
    to: Image,
    group: wgpu::BindGroup,
    before: TextureView,
}

struct Renderer {
    device: Device,
    queue: Queue,
    sampler: wgpu::Sampler,
    params: wgpu::Buffer,
    prepare: RenderPipeline,
    wave: RenderPipeline,
    cover_wave: RenderPipeline,
    cover: Option<Cover>,
    cover_output: Option<TextureView>,
    warp: RenderPipeline,
    indices: wgpu::Buffer,
    blended_warp: OnceCell<wgpu::BindGroup>,
    blended_prepare: OnceCell<wgpu::BindGroup>,
    wave_group: Option<wgpu::BindGroup>,
    blended: TextureView,
    output: Option<TextureView>,
    previous: Option<Album>,
    current: Option<Album>,
}

fn texture(
    device: &Device,
    width: u32,
    height: u32,
    format: TextureFormat,
    usage: TextureUsages,
) -> TextureView {
    device
        .create_texture(&wgpu::TextureDescriptor {
            label: Some("Kawarp"),
            size: wgpu::Extent3d {
                width,
                height,
                depth_or_array_layers: 1,
            },
            mip_level_count: 1,
            sample_count: 1,
            dimension: wgpu::TextureDimension::D2,
            format,
            usage: usage | TextureUsages::TEXTURE_BINDING,
            view_formats: &[],
        })
        .create_view(&Default::default())
}

fn blur_target(device: &Device) -> TextureView {
    texture(device, BLUR, BLUR, HDR, TextureUsages::RENDER_ATTACHMENT)
}

fn ensure_render_target(device: &Device, slot: &mut Option<TextureView>, width: u32, height: u32) {
    if slot
        .as_ref()
        .is_none_or(|view| view.texture().width() != width || view.texture().height() != height)
    {
        *slot = Some(texture(
            device,
            width,
            height,
            OUTPUT,
            TextureUsages::RENDER_ATTACHMENT,
        ));
    }
}

impl Renderer {
    fn new(device: &Device, queue: &Queue) -> Self {
        let module = device.create_shader_module(wgpu::ShaderModuleDescriptor {
            label: Some("Kawarp"),
            source: wgpu::ShaderSource::Wgsl(include_str!("kawarp.wgsl").into()),
        });
        let pipeline = |entry, format: TextureFormat| {
            device.create_render_pipeline(&wgpu::RenderPipelineDescriptor {
                label: Some(entry),
                layout: None,
                vertex: wgpu::VertexState {
                    module: &module,
                    entry_point: Some(if entry == "warp" {
                        "warp_grid"
                    } else {
                        "fullscreen"
                    }),
                    buffers: &[],
                    compilation_options: Default::default(),
                },
                fragment: Some(wgpu::FragmentState {
                    module: &module,
                    entry_point: Some(entry),
                    compilation_options: Default::default(),
                    targets: &[Some(format.into())],
                }),
                primitive: Default::default(),
                depth_stencil: None,
                multisample: Default::default(),
                multiview_mask: None,
                cache: None,
            })
        };
        Self {
            device: device.clone(),
            queue: queue.clone(),
            sampler: device.create_sampler(&wgpu::SamplerDescriptor {
                mag_filter: wgpu::FilterMode::Linear,
                min_filter: wgpu::FilterMode::Linear,
                ..Default::default()
            }),
            params: device.create_buffer(&wgpu::BufferDescriptor {
                label: Some("Kawarp animation"),
                size: 16,
                usage: wgpu::BufferUsages::UNIFORM | wgpu::BufferUsages::COPY_DST,
                mapped_at_creation: false,
            }),
            prepare: pipeline("prepare", HDR),
            wave: pipeline("wave", HDR),
            cover_wave: pipeline("cover_wave", OUTPUT),
            cover: None,
            cover_output: None,
            warp: pipeline("warp", OUTPUT),
            indices: grid_indices(device),
            blended_warp: OnceCell::new(),
            blended_prepare: OnceCell::new(),
            wave_group: None,
            blended: blur_target(device),
            previous: None,
            current: None,
            output: None,
        }
    }

    fn group(
        &self,
        pipeline: &RenderPipeline,
        source: &TextureView,
        incoming: Option<&TextureView>,
    ) -> wgpu::BindGroup {
        use wgpu::{BindGroupEntry, BindingResource};
        let entries = [
            BindGroupEntry {
                binding: 0,
                resource: BindingResource::TextureView(source),
            },
            BindGroupEntry {
                binding: 1,
                resource: BindingResource::Sampler(&self.sampler),
            },
            BindGroupEntry {
                binding: 2,
                resource: self.params.as_entire_binding(),
            },
            BindGroupEntry {
                binding: 3,
                resource: BindingResource::TextureView(incoming.unwrap_or(source)),
            },
        ];
        let count = if incoming.is_some() {
            4
        } else if pipeline == &self.prepare {
            2
        } else {
            3
        };
        self.device.create_bind_group(&wgpu::BindGroupDescriptor {
            label: None,
            layout: &pipeline.get_bind_group_layout(0),
            entries: &entries[..count],
        })
    }

    fn pass(
        &self,
        encoder: &mut wgpu::CommandEncoder,
        pipeline: &RenderPipeline,
        target: &TextureView,
        group: &wgpu::BindGroup,
        index: u32,
    ) {
        let mut pass = encoder.begin_render_pass(&wgpu::RenderPassDescriptor {
            label: Some("Kawarp"),
            color_attachments: &[Some(wgpu::RenderPassColorAttachment {
                view: target,
                resolve_target: None,
                depth_slice: None,
                ops: wgpu::Operations {
                    load: wgpu::LoadOp::Clear(wgpu::Color::BLACK),
                    store: wgpu::StoreOp::Store,
                },
            })],
            depth_stencil_attachment: None,
            timestamp_writes: None,
            occlusion_query_set: None,
            multiview_mask: None,
        });
        pass.set_pipeline(pipeline);
        pass.set_bind_group(0, group, &[]);
        if pipeline == &self.warp {
            pass.set_index_buffer(self.indices.slice(..), wgpu::IndexFormat::Uint16);
            pass.draw_indexed(0..INDEX_COUNT, 0, 0..1);
        } else {
            pass.draw(0..3, index..index + 1);
        }
    }

    fn upload(
        &self,
        pixels: &i_slint_core::graphics::SharedPixelBuffer<i_slint_core::graphics::Rgba8Pixel>,
    ) -> Option<TextureView> {
        let (w, h) = (pixels.width(), pixels.height());
        if w == 0 || h == 0 || w.max(h) > self.device.limits().max_texture_dimension_2d {
            return None;
        }
        let upload = texture(&self.device, w, h, OUTPUT, TextureUsages::COPY_DST);
        self.queue.write_texture(
            upload.texture().as_image_copy(),
            pixels.as_bytes(),
            wgpu::TexelCopyBufferLayout {
                offset: 0,
                bytes_per_row: Some(w * 4),
                rows_per_image: None,
            },
            upload.texture().size(),
        );
        Some(upload)
    }

    fn cover_input(&self, image: &Image) -> Option<TextureView> {
        if let Some(texture) = image.to_wgpu_30_texture() {
            return Some(texture.create_view(&Default::default()));
        }
        for album in [&self.current, &self.previous].into_iter().flatten() {
            if album.image == *image {
                return Some(album.artwork.clone());
            }
        }
        self.upload(&image.to_rgba8()?)
    }

    fn album(&self, encoder: &mut wgpu::CommandEncoder, image: &Image) -> Option<Album> {
        let pixels = image.to_rgba8()?;
        let (w, h) = (pixels.width(), pixels.height());
        let upload = self.upload(&pixels)?;
        let mut sum = 0.0;
        for y in 0..16 {
            for x in 0..16 {
                let i = (2 * y + 1) * h / 32 * w + (2 * x + 1) * w / 32;
                let p = pixels.as_slice()[i as usize];
                sum += p.r as f32 * 0.2126 + p.g as f32 * 0.7152 + p.b as f32 * 0.0722;
            }
        }
        let brightness = 0.3 / (sum * 0.75 / (256.0 * 255.0)).max(0.3);
        let blurred = blur_target(&self.device);
        let input = self.group(&self.prepare, &upload, None);
        self.pass(encoder, &self.prepare, &blurred, &input, 0);
        let blur_group = self.group(&self.prepare, &blurred, None);
        let scratch_group = self
            .blended_prepare
            .get_or_init(|| self.group(&self.prepare, &self.blended, None));
        for i in 1..=6 {
            let (src, dst) = if i % 2 == 1 {
                (&blur_group, &self.blended)
            } else {
                (scratch_group, &blurred)
            };
            self.pass(encoder, &self.prepare, dst, src, i);
        }
        Some(Album {
            image: image.clone(),
            artwork: upload,
            warp_group: self.group(&self.warp, &blurred, None),
            blurred,
            brightness,
        })
    }

    fn write_params(&self, frame: &Frame, brightness: f32) {
        let params = [frame.progress, frame.elapsed, frame.clock, brightness].map(f32::to_ne_bytes);
        self.queue
            .write_buffer(&self.params, 0, params.as_flattened());
    }

    fn render_cover(
        &mut self,
        encoder: &mut wgpu::CommandEncoder,
        previous: &Image,
        current: &Image,
        side: u32,
    ) -> Option<Image> {
        if side == 0 || side > self.device.limits().max_texture_dimension_2d {
            return None;
        }
        if self
            .cover
            .as_ref()
            .is_none_or(|c| c.from != *previous || c.to != *current)
        {
            let before = match &self.cover {
                Some(c) if c.from == *previous => c.before.clone(),
                _ => self.cover_input(previous)?,
            };
            let after = self.cover_input(current)?;
            let group = self.group(&self.cover_wave, &before, Some(&after));
            if self.cover_output.as_ref().is_some_and(|view| {
                view.texture() == before.texture() || view.texture() == after.texture()
            }) {
                self.cover_output = None;
            }
            self.cover = Some(Cover {
                from: previous.clone(),
                to: current.clone(),
                before,
                group,
            });
        }
        let cover = self.cover.as_ref()?;
        ensure_render_target(&self.device, &mut self.cover_output, side, side);
        let output = self.cover_output.as_ref()?;
        self.pass(encoder, &self.cover_wave, output, &cover.group, 0);
        Image::try_from(output.texture().clone()).ok()
    }

    fn render(
        &mut self,
        previous: &Image,
        current: &Image,
        outgoing: &Image,
        shown: &Image,
        frame: &Frame,
    ) -> Option<(Image, Option<Image>)> {
        let mut encoder = self.device.create_command_encoder(&Default::default());
        let changing = frame.progress < 1.0 && previous.size().width > 0;
        if self.current.as_ref().is_none_or(|a| a.image != *current) {
            let next = self.album(&mut encoder, current)?;
            if self.current.as_ref().is_some_and(|a| a.image == *previous) {
                self.previous = self.current.take();
            }
            self.wave_group = None;
            self.current = Some(next);
        }
        let current = self.current.as_ref()?;
        let mut brightness = current.brightness;
        let source = if changing {
            if self.previous.as_ref().is_none_or(|a| a.image != *previous) {
                self.wave_group = None;
                self.previous = Some(self.album(&mut encoder, previous)?);
            }
            let old = self.previous.as_ref()?;
            brightness =
                old.brightness + (brightness - old.brightness) * filter_ease(frame.elapsed);
            if self.wave_group.is_none() {
                self.wave_group =
                    Some(self.group(&self.wave, &old.blurred, Some(&current.blurred)));
            }
            self.pass(
                &mut encoder,
                &self.wave,
                &self.blended,
                self.wave_group.as_ref()?,
                0,
            );
            self.blended_warp
                .get_or_init(|| self.group(&self.warp, &self.blended, None))
        } else {
            self.wave_group = None;
            self.cover = None;
            self.previous = None;
            &current.warp_group
        };
        self.write_params(frame, brightness);
        ensure_render_target(&self.device, &mut self.output, frame.width, frame.height);
        let target = self.output.as_ref()?;
        self.pass(&mut encoder, &self.warp, target, source, 0);
        let backdrop = target.texture().clone();
        let cover = self.render_cover(&mut encoder, outgoing, shown, frame.cover_size);
        self.queue.submit([encoder.finish()]);
        Some((Image::try_from(backdrop).ok()?, cover))
    }
}

fn filter_ease(elapsed: f32) -> f32 {
    let x = (elapsed / 0.8).clamp(0.0, 1.0);
    let mut t = x;
    for _ in 0..5 {
        t -= (t * (0.75 + t * (t - 0.75)) - x) / (0.75 + t * (3.0 * t - 1.5));
    }
    t * (0.3 + t * (2.4 - 1.7 * t))
}
