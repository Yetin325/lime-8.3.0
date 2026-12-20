#include <system/CFFI.h>
#include <system/CFFIPointer.h>
#include <utils/Bytes.h>
#include "OpenGL.h"
#include "OpenGLBindings.h"
#include <graphics/RenderThread.h>
#include <thread>
#include <map>
#include <mutex>
#include <memory>
#include <utility>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <cstdio>
#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

#ifdef NEED_EXTENSIONS
#define DEFINE_EXTENSION
#include "OpenGLExtensions.h"
#undef DEFINE_EXTENSION
#endif

#ifdef HX_LINUX
#include <dlfcn.h>
#endif

#ifndef APIENTRY
#define APIENTRY GLAPIENTRY
#endif

#ifdef LIME_SDL
#include <SDL.h>
#endif


namespace lime {


	bool OpenGLBindings::initialized = false;
	RenderThread* OpenGLBindings::renderThread = nullptr;
	bool OpenGLBindings::isMultiThreaded = true;

	int OpenGLBindings::defaultFramebuffer = 0;
	int OpenGLBindings::defaultRenderbuffer = 0;
	void* OpenGLBindings::handle = 0;

	#ifdef NATIVE_TOOLKIT_SDL_ANGLE
	void* OpenGLBindings::eglHandle = 0;
	#endif

	#if (defined (HX_LINUX) || defined (HX_WINDOWS) || defined (HX_MACOS)) && !defined (NATIVE_TOOLKIT_SDL_ANGLE) && !defined (RASPBERRYPI)
	typedef void (APIENTRY * GL_DebugMessageCallback_Func)(GLDEBUGPROC, const void *);
	GL_DebugMessageCallback_Func glDebugMessageCallback_ptr = 0;
	#endif

	std::map<GLObjectType, std::map <GLuint, void*> > glObjects;
	std::map<void*, GLuint> glObjectIDs;
	std::map<void*, void*> glObjectPtrs;
	std::map<void*, GLObjectType> glObjectTypes;

	std::vector<std::pair<GLObjectType, GLuint>> gc_gl_ids;
	std::vector<void*> gc_gl_ptr;
	std::mutex gc_gl_mutex;
	std::atomic<bool> gc_gl_pending {false};

	// Track main-thread pixel-unpack state so glTexImage2D / glTexSubImage2D can stage
	// pixel bytes asynchronously onto RenderThread without RunCommandAndWait stalls.
	static int s_pixelUnpackBuffer = 0;
	static int s_unpackAlignment = 4;
	static int s_unpackRowLength = 0;
	static int s_unpackSkipRows = 0;
	static int s_unpackSkipPixels = 0;

	static std::mutex s_texStageMutex;
	static std::vector<std::vector<unsigned char>*> s_texStagePool;

	static int lime_gl_bytes_per_pixel (int format, int type) {
		if (type != GL_UNSIGNED_BYTE) return 0;
		switch (format) {
			case GL_RGBA:
			#ifdef GL_BGRA
			case GL_BGRA:
			#elif defined(GL_BGRA_EXT)
			case GL_BGRA_EXT:
			#else
			case 0x80E1:
			#endif
				return 4;
			case GL_RGB:
			#ifdef GL_BGR
			case GL_BGR:
			#else
			case 0x80E0:
			#endif
				return 3;
			case GL_LUMINANCE_ALPHA:
			#ifdef GL_RG
			case GL_RG:
			#endif
				return 2;
			case GL_ALPHA:
			case GL_LUMINANCE:
			#ifdef GL_RED
			case GL_RED:
			#endif
				return 1;
			default:
				return 0;
		}
	}

	static size_t lime_gl_calc_image_bytes (int width, int height, int format, int type) {
		if (width <= 0 || height <= 0) return 0;
		if (s_unpackRowLength != 0 || s_unpackSkipRows != 0 || s_unpackSkipPixels != 0) return 0;
		int bpp = lime_gl_bytes_per_pixel (format, type);
		if (bpp <= 0) return 0;
		size_t align = (s_unpackAlignment == 1 || s_unpackAlignment == 2 || s_unpackAlignment == 4 || s_unpackAlignment == 8)
			? static_cast<size_t>(s_unpackAlignment) : 4;
		size_t rowBytes = static_cast<size_t>(width) * static_cast<size_t>(bpp);
		size_t stride = (rowBytes + align - 1) & ~(align - 1);
		return stride * static_cast<size_t>(height - 1) + rowBytes;
	}

	static std::vector<unsigned char>* lime_gl_acquire_stage_buf (size_t byteSize) {
		std::vector<unsigned char>* best = nullptr;
		{
			std::lock_guard<std::mutex> lock (s_texStageMutex);
			if (!s_texStagePool.empty ()) {
				best = s_texStagePool.back ();
				s_texStagePool.pop_back ();
			}
		}
		if (!best) best = new std::vector<unsigned char> ();
		if (best->size () < byteSize) best->resize (byteSize);
		return best;
	}

	static void lime_gl_release_stage_buf (std::vector<unsigned char>* buf) {
		if (!buf) return;
		// Retain up to 3 reusable buffers (<= 16 MiB each) so 60fps video streaming has 0 malloc/free churn.
		const size_t kMaxRetainedBytes = 16u * 1024u * 1024u;
		bool kept = false;
		if (buf->capacity () <= kMaxRetainedBytes) {
			std::lock_guard<std::mutex> lock (s_texStageMutex);
			if (s_texStagePool.size () < 3) {
				s_texStagePool.push_back (buf);
				kept = true;
			}
		}
		if (!kept) delete buf;
	}

	namespace {
		enum class ContextRouting { Direct, Worker, Unavailable };

		ContextRouting contextRouting = ContextRouting::Worker;
		bool contextTransferring = false;
		bool multiThreadedRequested = true;
		constexpr int contextSwitchTimeoutMS = 2000;

		void ApplyContextRouting (ContextRouting routing) {
			contextRouting = routing;
			OpenGLBindings::isMultiThreaded = routing != ContextRouting::Direct;
			if (auto* thread = OpenGLBindings::renderThread) {
				thread->SetSubmissionEnabled (routing == ContextRouting::Worker);
			}
		}

		template<typename Storage, typename Execute>
		class GLCommandWithStorage {
		public:
			GLCommandWithStorage (Storage&& storage, Execute&& execute)
				: storage (std::move (storage)), execute (std::move (execute)) {}

			void operator() () { execute (storage); }

		private:
			Storage storage;
			Execute execute;
		};

		template<typename Storage, typename Execute>
		bool QueueGLCommand (Storage&& storage, Execute&& execute) {
			return OpenGLBindings::renderThread->PushCommand (
				GLCommandWithStorage<Storage, Execute> (std::move (storage), std::move (execute)));
		}

		template<typename Array, typename Deleter, typename Execute>
		bool QueueGLBuffer (std::unique_ptr<Array, Deleter>&& buffer, Execute execute) {
			return QueueGLCommand (std::move (buffer), [execute] (const std::unique_ptr<Array, Deleter>& storage) {
				execute (storage.get ());
			});
		}

		using GLBytes = std::unique_ptr<void, decltype (&std::free)>;

		GLBytes CopyGLBytes (double address, int length) {
			GLBytes copy (nullptr, std::free);
			if (address == 0 || length <= 0) return copy;

			copy.reset (std::malloc (length));
			if (copy) memcpy (copy.get (), reinterpret_cast<const void*> (static_cast<uintptr_t> (address)), length);
			else SDL_LogError (SDL_LOG_CATEGORY_RENDER, "Could not allocate %d bytes for a GL command", length);
			return copy;
		}

		constexpr int quadVertexFloats = 16;
		constexpr int quadBytes = quadVertexFloats * sizeof(float);
		static_assert(sizeof(float) == 4, "Quad vertices require 32-bit floats");

		template<typename Element>
		bool CopyQuadArray (const Element* source, int count, std::vector<Element>& target) {
			if (count == 0) return true;
			if (source == nullptr || count < 0) return false;
			target.assign (source, source + count);
			return true;
		}

		struct QuadPoint {
			double x;
			double y;
		};

		struct QuadTransform {
			double horizontalX = 1.0;
			double horizontalY = 0.0;
			double verticalX = 0.0;
			double verticalY = 1.0;

			void SetBasis (const double* values) {
				horizontalX = values[0];
				horizontalY = values[1];
				verticalX = values[2];
				verticalY = values[3];
			}

			void WriteVertex (float* vertex, const QuadPoint& position, const QuadPoint& origin, const QuadPoint& texture) const {
				vertex[0] = static_cast<float> (position.x * horizontalX + position.y * verticalX + origin.x);
				vertex[1] = static_cast<float> (position.x * horizontalY + position.y * verticalY + origin.y);
				vertex[2] = static_cast<float> (texture.x);
				vertex[3] = static_cast<float> (texture.y);
			}
		};

		class QuadBufferBatch {
		public:
			bool Snapshot (value source, int remainingQuads) {
				if (!val_is_object (source)) return false;
				static const int rectsField = val_id ("rects");
				static const int indicesField = val_id ("indices");
				static const int transformsField = val_id ("transforms");
				static const int bitmapWidthField = val_id ("bitmapWidth");
				static const int bitmapHeightField = val_id ("bitmapHeight");

				const value rectangles = val_field (source, rectsField);
				const value indices = val_field (source, indicesField);
				const value transforms = val_field (source, transformsField);
				const value width = val_field (source, bitmapWidthField);
				const value height = val_field (source, bitmapHeightField);
				const bool indexed = !val_is_null (indices);
				const bool transformed = !val_is_null (transforms);
				if (!val_is_array (rectangles) || (indexed && !val_is_array (indices))
					|| (transformed && !val_is_array (transforms)) || !val_is_int (width) || !val_is_int (height)) return false;

				bitmapWidth = val_int (width);
				bitmapHeight = val_int (height);
				const int rectangleCount = val_array_size (rectangles) / 4;
				quadCount = indexed ? val_array_size (indices) : rectangleCount;
				if (bitmapWidth <= 0 || bitmapHeight <= 0 || rectangleCount < 0
					|| quadCount < 0 || quadCount > remainingQuads) return false;
				if (quadCount == 0) return true;

				const int transformFieldsPerQuad = transformed ? val_array_size (transforms) / quadCount : 0;
				transformStride = transformFieldsPerQuad >= 6 ? 6 : transformFieldsPerQuad >= 4 ? 4 : transformFieldsPerQuad >= 2 ? 2 : 0;
				return CopyQuadArray (val_array_double (rectangles), rectangleCount * 4, rectangleSnapshot)
					&& (!indexed || CopyQuadArray (val_array_int (indices), quadCount, indexSnapshot))
					&& (transformStride == 0 || CopyQuadArray (val_array_double (transforms), quadCount * transformStride, transformSnapshot));
			}

			int Count () const { return quadCount; }

			void Expand (QuadTransform& matrix, float* destination) const {
				for (int slot = 0; slot < quadCount; ++slot) {
					const int index = indexSnapshot.empty () ? slot : indexSnapshot[slot];
					if (index < 0 || static_cast<std::size_t> (index) >= rectangleSnapshot.size () / 4) {
						std::fill_n (destination, quadVertexFloats, 0.0f);
					} else {
						ExpandQuad (&rectangleSnapshot[static_cast<std::size_t> (index) * 4], slot, matrix, destination);
					}
					destination += quadVertexFloats;
				}
			}

		private:
			void ExpandQuad (const double* rectangle, int slot, QuadTransform& matrix, float* destination) const {
				const double width = rectangle[2];
				const double height = rectangle[3];
				if (width <= 0.0 || height <= 0.0) {
					std::fill_n (destination, quadVertexFloats, 0.0f);
					return;
				}

				const double x = rectangle[0];
				const double y = rectangle[1];
				double translatedX = x;
				double translatedY = y;
				if (transformStride > 0) {
					const double* transform = &transformSnapshot[static_cast<std::size_t> (slot) * transformStride];
					if (transformStride >= 4) matrix.SetBasis (transform);
					if (transformStride == 2 || transformStride == 6) {
						translatedX = transform[transformStride - 2];
						translatedY = transform[transformStride - 1];
					}
				}

				const double u0 = x / bitmapWidth;
				const double v0 = y / bitmapHeight;
				const double u1 = (x + width) / bitmapWidth;
				const double v1 = (y + height) / bitmapHeight;
				const QuadPoint origin {translatedX, translatedY};
				matrix.WriteVertex (destination, {0.0, 0.0}, origin, {u0, v0});
				matrix.WriteVertex (destination + 4, {width, 0.0}, origin, {u1, v0});
				matrix.WriteVertex (destination + 8, {0.0, height}, origin, {u0, v1});
				matrix.WriteVertex (destination + 12, {width, height}, origin, {u1, v1});
			}

			std::vector<double> rectangleSnapshot;
			std::vector<int> indexSnapshot;
			std::vector<double> transformSnapshot;
			int quadCount = 0;
			int transformStride = 0;
			int bitmapWidth = 0;
			int bitmapHeight = 0;
		};

		struct QuadBufferUpload {
			std::vector<QuadBufferBatch> batches;
			std::unique_ptr<float[]> vertices;
			std::uint64_t frame = 0;
			const char* phase = "render";
			int quadCount = 0;
			GLenum usage = GL_STATIC_DRAW;

			void operator() () {
				const auto started = frame ? FrameTimeline::Now () : 0;
				QuadTransform matrix;
				float* destination = vertices.get ();
				for (const auto& batch : batches) {
					batch.Expand (matrix, destination);
					destination += batch.Count () * quadVertexFloats;
				}

				const int byteLength = quadCount * quadBytes;
				glBufferData (GL_ARRAY_BUFFER, byteLength, vertices.get (), usage);
				if (started) FrameTimeline::Write ({"quad_buffer_upload", frame, started, FrameTimeline::Now (),
					static_cast<std::uint64_t> (quadCount), static_cast<std::uint64_t> (byteLength), "worker", 0, phase});
			}
		};

		bool QuadBufferUploadEnabled () {
			const char* configured = std::getenv ("NOVAFLARE_QUAD_UPLOAD");
			return !configured || std::strcmp (configured, "0") != 0;
		}

		class MeshUploadTarget {
		public:
			static bool Accepts (int count, int floatsPerItem) {
				return count > 0 && count <= (std::numeric_limits<int>::max) () / (floatsPerItem * static_cast<int> (sizeof (float)));
			}

			bool Prepare (int count, int floatsPerItem, GLenum bufferUsage) {
				if (!Accepts (count, floatsPerItem)) return false;
				const int floatCount = count * floatsPerItem;
				vertices.reset (new (std::nothrow) float[floatCount]);
				if (!vertices) return false;
				items = count;
				byteLength = floatCount * sizeof (float);
				usage = bufferUsage;
				frame = FrameTimeline::CurrentWork ();
				phase = FrameTimeline::IsUpdate () ? "update" : "render";
				return true;
			}

			float* Data () const { return vertices.get (); }
			std::uint64_t Begin () const { return frame ? FrameTimeline::Now () : 0; }

			void Upload (const char* event, std::uint64_t started) const {
				glBufferData (GL_ARRAY_BUFFER, byteLength, Data (), usage);
				if (started) FrameTimeline::Write ({event, frame, started, FrameTimeline::Now (),
					static_cast<std::uint64_t> (items), static_cast<std::uint64_t> (byteLength), "worker", 0, phase});
			}

		private:
			std::unique_ptr<float[]> vertices;
			GLenum usage = GL_STATIC_DRAW;
			int items = 0;
			int byteLength = 0;
			std::uint64_t frame = 0;
			const char* phase = "render";
		};

		class TriangleBufferBatch {
		public:
			bool Snapshot (value source, int remaining, int vertexSize) {
				if (!val_is_object (source)) return false;
				static const int verticesField = val_id ("vertices");
				static const int indicesField = val_id ("indices");
				static const int uvtDataField = val_id ("uvtData");
				const value coordinates = val_field (source, verticesField);
				const value elementIndices = val_field (source, indicesField);
				const value uvt = val_field (source, uvtDataField);
				if (!val_is_array (coordinates)) return false;
				const int coordinateCount = val_array_size (coordinates);
				if (coordinateCount == 0 || coordinateCount % 2 != 0) return false;
				const int sourceCount = coordinateCount / 2;
				if (!SnapshotIndices (elementIndices, sourceCount, remaining) || !SnapshotTexture (source, uvt, sourceCount, vertexSize)) return false;
				return CopyQuadArray (val_array_double (coordinates), coordinateCount, positions);
			}

			int Count () const { return vertexCount; }

			void Expand (float* destination, int vertexSize) const {
				const QuadPoint extent = ImplicitTextureExtent ();
				for (int slot = 0; slot < vertexCount; ++slot) {
					const int index = indices.empty () ? slot : indices[slot];
					const double* position = positions.data () + 2 * index;
					const QuadPoint uv = TextureCoordinates (index, position, extent);
					if (vertexSize == 6) {
						const double perspective = textureValues[3 * index + 2];
						destination[0] = static_cast<float> (position[0] / perspective);
						destination[1] = static_cast<float> (position[1] / perspective);
						destination[2] = 0;
						destination[3] = static_cast<float> (1.0 / perspective);
					} else {
						destination[0] = static_cast<float> (position[0]);
						destination[1] = static_cast<float> (position[1]);
					}
					destination[vertexSize - 2] = static_cast<float> (uv.x);
					destination[vertexSize - 1] = static_cast<float> (uv.y);
					destination += vertexSize;
				}
			}

		private:
			bool SnapshotIndices (value source, int sourceCount, int remaining) {
				const bool indexed = !val_is_null (source);
				if (indexed && !val_is_array (source)) return false;
				vertexCount = indexed ? val_array_size (source) : sourceCount;
				if (vertexCount <= 0 || vertexCount > remaining) return false;
				if (!indexed) return true;
				if (!CopyQuadArray (val_array_int (source), vertexCount, indices)) return false;
				return std::all_of (indices.begin (), indices.end (), [sourceCount] (int index) {
					return index >= 0 && index < sourceCount;
				});
			}

			bool SnapshotTexture (value source, value uvt, int sourceCount, int vertexSize) {
				if (!val_is_null (uvt)) {
					if (!val_is_array (uvt)) return false;
					const int suppliedStride = val_array_size (uvt) / sourceCount;
					textureStride = vertexSize == 6 ? 3 : 2;
					if (suppliedStride < textureStride || (vertexSize == 4 && suppliedStride >= 3)) return false;
					return CopyQuadArray (val_array_double (uvt), sourceCount * textureStride, textureValues);
				}
				if (vertexSize != 4) return false;
				static const int bitmapWidthField = val_id ("bitmapWidth");
				static const int bitmapHeightField = val_id ("bitmapHeight");
				const value width = val_field (source, bitmapWidthField);
				const value height = val_field (source, bitmapHeightField);
				if (!val_is_int (width) || !val_is_int (height)) return false;
				bitmapWidth = val_int (width);
				bitmapHeight = val_int (height);
				return (bitmapWidth == 0 && bitmapHeight == 0) || (bitmapWidth > 0 && bitmapHeight > 0);
			}

			QuadPoint ImplicitTextureExtent () const {
				if (!bitmapWidth) return {0.0, 0.0};
				QuadPoint minimum {positions[0], positions[1]};
				QuadPoint maximum = minimum;
				for (std::size_t offset = 2; offset < positions.size (); offset += 2) {
					const double x = positions[offset];
					const double y = positions[offset + 1];
					if (x < minimum.x) minimum.x = x;
					else if (x > maximum.x) maximum.x = x;
					if (y < minimum.y) minimum.y = y;
					else if (y > maximum.y) maximum.y = y;
				}
				return {maximum.x - minimum.x, maximum.y - minimum.y};
			}

			QuadPoint TextureCoordinates (int index, const double* position, const QuadPoint& extent) const {
				if (textureStride > 0) {
					const double* uv = textureValues.data () + index * textureStride;
					return {uv[0], uv[1]};
				}
				if (!bitmapWidth) return {0.0, 0.0};
				// Keep OpenFL's implicit-UV arithmetic, including degenerate geometry.
				return {extent.x * (position[0] / extent.x) / bitmapWidth, extent.y * (position[1] / extent.y) / bitmapHeight};
			}

			std::vector<double> positions;
			std::vector<int> indices;
			std::vector<double> textureValues;
			int vertexCount = 0;
			int textureStride = 0;
			int bitmapWidth = 0;
			int bitmapHeight = 0;
		};

		class TriangleBufferUpload {
		public:
			bool Snapshot (value source, int vertexCount, int size, GLenum usage) {
				if ((size != 4 && size != 6) || !MeshUploadTarget::Accepts (vertexCount, size) || !val_is_array (source)) return false;
				vertexSize = size;
				const int batchCount = val_array_size (source);
				int captured = 0;
				for (int index = 0; index < batchCount; ++index) {
					TriangleBufferBatch batch;
					if (!batch.Snapshot (val_array_i (source, index), vertexCount - captured, vertexSize)) return false;
					captured += batch.Count ();
					batches.emplace_back (std::move (batch));
				}
				return captured == vertexCount && target.Prepare (vertexCount, vertexSize, usage);
			}

			void operator() () {
				const auto started = target.Begin ();
				float* destination = target.Data ();
				for (const auto& batch : batches) {
					batch.Expand (destination, vertexSize);
					destination += batch.Count () * vertexSize;
				}
				target.Upload ("triangle_buffer_upload", started);
			}

		private:
			std::vector<TriangleBufferBatch> batches;
			MeshUploadTarget target;
			int vertexSize = 0;
		};

		class TileBufferUpload {
		public:
			bool Snapshot (value source, int flags, GLenum usage) {
				if (flags < 0 || flags > 3 || !val_is_array (source)) return false;
				const int attributeCount = ((flags & 1) ? 1 : 0) + ((flags & 2) ? 8 : 0);
				vertexSize = 4 + attributeCount;
				recordSize = 12 + attributeCount;
				const int inputSize = val_array_size (source);
				if (inputSize <= 0 || inputSize % recordSize != 0) return false;
				const int tileCount = inputSize / recordSize;
				return MeshUploadTarget::Accepts (tileCount, 4 * vertexSize)
					&& CopyQuadArray (val_array_double (source), inputSize, records)
					&& target.Prepare (tileCount, 4 * vertexSize, usage);
			}

			void operator() () {
				const auto started = target.Begin ();
				float* destination = target.Data ();
				for (std::size_t offset = 0; offset < records.size (); offset += recordSize) {
					ExpandTile (records.data () + offset, destination);
					destination += 4 * vertexSize;
				}
				target.Upload ("tile_buffer_upload", started);
			}

		private:
			void ExpandTile (const double* record, float* output) const {
				QuadTransform matrix;
				matrix.SetBasis (record);
				const QuadPoint origin {record[4], record[5]};
				matrix.WriteVertex (output, {0.0, 0.0}, origin, {record[8], record[9]});
				matrix.WriteVertex (output + vertexSize, {record[6], 0.0}, origin, {record[10], record[9]});
				matrix.WriteVertex (output + 2 * vertexSize, {0.0, record[7]}, origin, {record[8], record[11]});
				matrix.WriteVertex (output + 3 * vertexSize, {record[6], record[7]}, origin, {record[10], record[11]});
				for (int attribute = 4; attribute < vertexSize; ++attribute) {
					const auto value = static_cast<float> (record[12 + attribute - 4]);
					for (int vertex = 0; vertex < 4; ++vertex) output[vertex * vertexSize + attribute] = value;
				}
			}

			std::vector<double> records;
			MeshUploadTarget target;
			int vertexSize = 0;
			int recordSize = 0;
		};

		bool MeshUploadEnabled () {
			const char* configured = std::getenv ("NOVAFLARE_MESH_UPLOAD");
			return !configured || std::strcmp (configured, "0") != 0;
		}

		template<typename Upload, typename Capture>
		bool TryQueueMeshUpload (const Capture& capture) {
			static const bool enabled = MeshUploadEnabled ();
			if (!enabled || !OpenGLBindings::renderThread || !OpenGLBindings::isMultiThreaded || !OpenGLBindings::CanRender ()) return false;
			try {
				Upload upload;
				return capture (upload) && OpenGLBindings::renderThread->PushCommand (std::move (upload));
			} catch (const std::bad_alloc&) {
				return false;
			} catch (const std::length_error&) {
				return false;
			}
		}

		constexpr int shaderFloatBytes = sizeof (GLfloat);

		bool ValidShaderFloatCount (int count) {
			return count > 0 && count <= (std::numeric_limits<int>::max) () / shaderFloatBytes;
		}

		bool ShaderInputsWorkerReady () {
			static const bool enabled = [] () {
				const char* configured = std::getenv ("NOVAFLARE_SHADER_INPUTS");
				return !configured || std::strcmp (configured, "0") != 0;
			} ();
			return enabled && contextRouting == ContextRouting::Worker && OpenGLBindings::renderThread
				&& OpenGLBindings::renderThread->IsRunning ();
		}

		struct ShaderInputTrace {
			std::uint64_t frame = FrameTimeline::CurrentWork ();
			const char* phase = FrameTimeline::IsUpdate () ? "update" : "render";

			std::uint64_t Begin () const { return frame ? FrameTimeline::Now () : 0; }

			void End (const char* event, std::uint64_t started, int packed, int bytes) const {
				if (started) FrameTimeline::Write ({event, frame, started, FrameTimeline::Now (),
					static_cast<std::uint64_t> (packed), static_cast<std::uint64_t> (bytes), "worker", 0, phase});
			}
		};

		bool CopyShaderFloats (value source, int count, std::vector<double>& values) {
			const auto* data = val_array_double (source);
			if (!data) return false;
			values.assign (data, data + count);
			return true;
		}

		void PackShaderFloats (const std::vector<double>& source, GLfloat* output) {
			std::transform (source.begin (), source.end (), output, [] (double number) { return static_cast<GLfloat> (number); });
		}

		class UniformMatrixUpload {
		public:
			bool Snapshot (int uniformLocation, int matrixDimension, value source) {
				if (uniformLocation < 0 || matrixDimension < 2 || matrixDimension > 4 || !val_is_array (source)) return false;
				const int matrixSize = matrixDimension * matrixDimension;
				if (val_array_size (source) < matrixSize) return false;
				const auto* data = val_array_double (source);
				if (!data) return false;
				std::memcpy (values, data, matrixSize * sizeof (double));
				location = uniformLocation;
				dimension = matrixDimension;
				return true;
			}

			void operator() () {
				const auto started = trace.Begin ();
				const int size = dimension * dimension;
				GLfloat converted[16];
				std::transform (values, values + size, converted, [] (double number) { return static_cast<GLfloat> (number); });
				switch (dimension) {
					case 2: glUniformMatrix2fv (location, 1, GL_FALSE, converted); break;
					case 3: glUniformMatrix3fv (location, 1, GL_FALSE, converted); break;
					case 4: glUniformMatrix4fv (location, 1, GL_FALSE, converted); break;
				}
				trace.End ("uniform_matrix_pack", started, size, size * shaderFloatBytes);
			}

		private:
			ShaderInputTrace trace;
			double values[16] = {};
			int location = -1;
			int dimension = 0;
		};

		struct ProjectionAffine {
			double m00, m10, m01, m11, translateX, translateY;

			ProjectionAffine Concat (const ProjectionAffine& world) const {
				return {
					m00 * world.m00 + m10 * world.m01,
					m00 * world.m10 + m10 * world.m11,
					m01 * world.m00 + m11 * world.m01,
					m01 * world.m10 + m11 * world.m11,
					translateX * world.m00 + translateY * world.m01 + world.translateX,
					translateX * world.m10 + translateY * world.m11 + world.translateY
				};
			}

			bool AllowsAutoSnapping () const {
				return m10 == 0 && m01 == 0 && m00 > 0.999 && m00 < 1.001 && m11 > 0.999 && m11 < 1.001;
			}
		};

		double RoundProjectionOffset (double value) {
			// hxcpp Math.round uses floor(value + 0.5) followed by a Haxe Int conversion.
			const auto bits = static_cast<std::uint32_t> (static_cast<std::int64_t> (std::floor (value + 0.5)));
			return bits < 0x80000000u ? static_cast<double> (bits) : static_cast<double> (bits) - 4294967296.0;
		}

		class ProjectionMatrixUpload {
		public:
			bool Snapshot (int uniformLocation, value source, int projectionFlags) {
				if (uniformLocation < 0 || (projectionFlags & ~(snapMask | flipFlag)) != 0 || (projectionFlags & snapMask) == snapMask
					|| !val_is_array (source) || val_array_size (source) != valueCount) return false;
				const auto* data = val_array_double (source);
				if (!data) return false;
				std::memcpy (values, data, sizeof (values));
				// Keep snapping within the range that hxcpp can convert through a signed 64-bit integer.
				if ((projectionFlags & snapMask) != 0 && !std::all_of (values, values + affineValueCount, [] (double number) {
					return number >= -1000000000.0 && number <= 1000000000.0;
				})) return false;
				location = uniformLocation;
				flags = projectionFlags;
				return true;
			}

			void operator() () const {
				const auto started = trace.Begin ();
				const ProjectionAffine object = {values[0], values[1], values[2], values[3], values[4], values[5]};
				const ProjectionAffine world = {values[6], values[7], values[8], values[9], values[10], values[11]};
				auto transform = object.Concat (world);
				const int pixelSnapping = flags & snapMask;
				if (pixelSnapping == snapAlways || (pixelSnapping == snapAuto && transform.AllowsAutoSnapping ())) {
					transform.translateX = RoundProjectionOffset (transform.translateX);
					transform.translateY = RoundProjectionOffset (transform.translateY);
				}
				const bool flipped = (flags & flipFlag) != 0;
				const double projectionX = values[12];
				const double projectionY = flipped ? -values[13] : values[13];
				const GLfloat matrix[] = {
					static_cast<GLfloat> (transform.m00 * projectionX), static_cast<GLfloat> (transform.m10 * projectionY), 0, 0,
					static_cast<GLfloat> (transform.m01 * projectionX), static_cast<GLfloat> (transform.m11 * projectionY), 0, 0,
					0, 0, -0.001f, 0,
					static_cast<GLfloat> (transform.translateX * projectionX - 1),
					static_cast<GLfloat> (transform.translateY * projectionY + (flipped ? 1 : -1)), 0, 1
				};
				glUniformMatrix4fv (location, 1, GL_FALSE, matrix);
				trace.End ("projection_matrix_build", started, 16, sizeof (matrix));
			}

		private:
			static constexpr int valueCount = 14;
			static constexpr int affineValueCount = 12;
			static constexpr int snapMask = 3;
			static constexpr int snapAuto = 1;
			static constexpr int snapAlways = 2;
			static constexpr int flipFlag = 4;
			ShaderInputTrace trace;
			double values[valueCount] = {};
			int location = -1;
			int flags = 0;
		};

		char* ShaderParamBytes (value bytes, int offset, int floatCount) {
			if (offset < 0 || !ValidShaderFloatCount (floatCount) || !val_is_object (bytes)) return nullptr;
			static const int lengthField = val_id ("length");
			static const int bytesField = val_id ("b");
			const value declaredLength = val_field (bytes, lengthField);
			if (!val_is_int (declaredLength)) return nullptr;
			const auto backing = val_to_buffer (val_field (bytes, bytesField));
			if (!backing) return nullptr;
			const int length = (std::min) (val_int (declaredLength), buffer_size (backing));
			if (offset > length || floatCount * shaderFloatBytes > length - offset) return nullptr;
			char* data = buffer_data (backing);
			return data ? data + offset : nullptr;
		}

		class ShaderParamSegment {
		public:
			bool Snapshot (value source, int previousEnd, int limit) {
				if (!val_is_object (source) || !ReadRepetition (source)) return false;
				static const int offsetField = val_id ("offset");
				static const int valuesField = val_id ("values");
				const value start = val_field (source, offsetField);
				const value data = val_field (source, valuesField);
				if (!val_is_int (start) || !val_is_array (data)) return false;
				offset = val_int (start);
				const int count = val_array_size (data);
				return offset >= previousEnd && offset <= limit && count > 0 && count % components == 0
					&& count <= (limit - offset) / repeat && CopyShaderFloats (data, count, values);
			}

			int Offset () const { return offset; }
			int CompactCount () const { return static_cast<int> (values.size ()); }
			int Count () const { return CompactCount () * repeat; }
			int End () const { return offset + Count (); }
			bool IsRepeated () const { return repeat > 1; }

			void WriteValues (GLfloat* destination) const {
				PackShaderFloats (values, destination + offset);
			}

			void WriteRepeated (GLfloat* destination) const {
				RepeatToBytes (reinterpret_cast<char*> (destination + offset));
			}

			void WriteToBytes (char* destination) const {
				char* position = destination + offset * shaderFloatBytes;
				if (IsRepeated ()) {
					RepeatToBytes (position);
					return;
				}
				for (double value : values) {
					const auto converted = static_cast<GLfloat> (value);
					std::memcpy (position, &converted, sizeof (converted));
					position += shaderFloatBytes;
				}
			}

		private:
			bool ReadRepetition (value source) {
				static const int repeatField = val_id ("repeat");
				static const int componentsField = val_id ("components");
				const value repeatValue = val_field (source, repeatField);
				const value componentsValue = val_field (source, componentsField);
				if (val_is_int (repeatValue)) repeat = val_int (repeatValue);
				else if (!val_is_null (repeatValue)) return false;
				if (val_is_int (componentsValue)) components = val_int (componentsValue);
				else if (!val_is_null (componentsValue)) return false;
				return repeat > 0 && (components == 1 || components == 4);
			}

			void RepeatToBytes (char* destination) const {
				const int tupleBytes = components * shaderFloatBytes;
				const int compactCount = CompactCount ();
				for (int start = 0; start < compactCount; start += components) {
					GLfloat tuple[4];
					for (int component = 0; component < components; ++component) {
						tuple[component] = static_cast<GLfloat> (values[start + component]);
					}
					for (int vertex = 0; vertex < repeat; ++vertex) {
						std::memcpy (destination, tuple, tupleBytes);
						destination += tupleBytes;
					}
				}
			}

			int offset = 0;
			int repeat = 1;
			int components = 1;
			std::vector<double> values;
		};

		class ShaderParamsSnapshot {
		public:
			bool Capture (value source, value bytes, int byteOffset, int floatCount) {
				if (!ValidShaderFloatCount (floatCount) || !val_is_array (source)) return false;
				const int segmentCount = val_array_size (source);
				if (segmentCount <= 0 || segmentCount > floatCount) return false;
				segments.reserve (segmentCount);
				int previousEnd = 0;
				for (int index = 0; index < segmentCount; ++index) {
					ShaderParamSegment segment;
					if (!segment.Snapshot (val_array_i (source, index), previousEnd, floatCount)) return false;
					previousEnd = segment.End ();
					packedCount += segment.Count ();
					if (segment.IsRepeated ()) {
						repeatedCompactCount += segment.CompactCount ();
						repeatedExpandedCount += segment.Count ();
					}
					segments.emplace_back (std::move (segment));
				}
				output.reset (new (std::nothrow) GLfloat[floatCount]);
				if (!output) return false;
				length = floatCount;
				const char* data = ShaderParamBytes (bytes, byteOffset, floatCount);
				if (!data) return false;
				CopyReadyRanges (data);
				return true;
			}

			void Upload (GLenum usage, const ShaderInputTrace& trace) {
				const auto started = trace.Begin ();
				bool packedNow = false;
				// A window change can leave commands pending on a different render worker.
				std::call_once (packOnce, [this, &packedNow, &trace] () {
					PackOutput (trace);
					packedNow = true;
				});
				const int bytes = length * shaderFloatBytes;
				glBufferData (GL_ARRAY_BUFFER, bytes, output.get (), usage);
				trace.End (packedNow ? "shader_attribute_pack" : "shader_attribute_upload",
					started, packedNow ? packedCount : length, bytes);
			}

			bool Materialize (value bytes, int byteOffset, int floatCount) const {
				if (floatCount != length) return false;
				char* destination = ShaderParamBytes (bytes, byteOffset, floatCount);
				if (!destination) return false;
				for (const auto& segment : segments) segment.WriteToBytes (destination);
				return true;
			}

		private:
			void PackOutput (const ShaderInputTrace& trace) {
				for (const auto& segment : segments) {
					if (!segment.IsRepeated ()) segment.WriteValues (output.get ());
				}
				if (!repeatedExpandedCount) return;
				const auto started = trace.Begin ();
				for (const auto& segment : segments) {
					if (segment.IsRepeated ()) segment.WriteRepeated (output.get ());
				}
				trace.End ("shader_quad_attribute_expand", started, repeatedCompactCount, repeatedExpandedCount);
			}

			void CopyReadyRanges (const char* data) {
				int previousEnd = 0;
				for (const auto& segment : segments) {
					CopyReadyRange (data, previousEnd, segment.Offset ());
					previousEnd = segment.End ();
				}
				CopyReadyRange (data, previousEnd, length);
			}

			void CopyReadyRange (const char* data, int start, int end) {
				if (end > start) std::memcpy (output.get () + start, data + start * shaderFloatBytes, (end - start) * shaderFloatBytes);
			}

			std::vector<ShaderParamSegment> segments;
			std::unique_ptr<GLfloat[]> output;
			std::once_flag packOnce;
			int length = 0;
			int packedCount = 0;
			int repeatedCompactCount = 0;
			int repeatedExpandedCount = 0;
		};

		std::shared_ptr<ShaderParamsSnapshot> CaptureShaderParams (value segments, value bytes, int byteOffset, int floatCount) {
			try {
				auto snapshot = std::make_shared<ShaderParamsSnapshot> ();
				if (!snapshot->Capture (segments, bytes, byteOffset, floatCount)) return {};
				return snapshot;
			} catch (const std::bad_alloc&) {
				return {};
			} catch (const std::length_error&) {
				return {};
			}
		}

		struct ShaderParamsTicket {
			explicit ShaderParamsTicket (std::shared_ptr<ShaderParamsSnapshot> snapshot) : snapshot (std::move (snapshot)) {}
			std::shared_ptr<ShaderParamsSnapshot> snapshot;
		};

		vkind ShaderParamsTicketKind () {
			static vkind kind = alloc_kind ();
			return kind;
		}

		ShaderParamsTicket* ShaderParamsTicketFromValue (value ticket) {
			if (!val_is_abstract (ticket)) return nullptr;
			return static_cast<ShaderParamsTicket*> (val_to_kind (ticket, ShaderParamsTicketKind ()));
		}

		void FinalizeShaderParamsTicket (value ticket) {
			delete ShaderParamsTicketFromValue (ticket);
		}

		bool RemoveGLObjectID (void* object, GLObjectType type, GLuint id) {
			glObjectIDs.erase (object);
			auto& objects = glObjects[type];
			auto entry = objects.find (id);
			if (entry == objects.end () || entry->second != object) return false;
			objects.erase (entry);
			return true;
		}

		void* DeregisterGLObject (void* object) {
			std::lock_guard<std::mutex> lock (gc_gl_mutex);
			auto type = glObjectTypes.find (object);
			auto id = glObjectIDs.find (object);
			if (type != glObjectTypes.end () && id != glObjectIDs.end ()) {
				RemoveGLObjectID (object, type->second, id->second);
			}
			glObjectTypes.erase (object);

			auto pointer = glObjectPtrs.find (object);
			if (pointer == glObjectPtrs.end ()) return nullptr;
			void* handle = pointer->second;
			glObjectPtrs.erase (pointer);
			return handle;
		}

		void* FindGLObject (GLObjectType type, GLuint id) {
			std::lock_guard<std::mutex> lock (gc_gl_mutex);
			auto& objects = glObjects[type];
			auto entry = objects.find (id);
			return entry == objects.end () ? nullptr : entry->second;
		}

		void RegisterGLObject (void* object, GLObjectType type, GLuint id, void* handle) {
			std::lock_guard<std::mutex> lock (gc_gl_mutex);
			glObjects[type][id] = object;
			glObjectIDs[object] = id;
			glObjectPtrs[object] = handle;
			glObjectTypes[object] = type;
		}
	}

	void OpenGLBindings::BindRenderThread (RenderThread* thread) {
		renderThread = thread;
	}

	void OpenGLBindings::UnbindRenderThread (RenderThread* thread) {
		if (!thread || renderThread != thread) return;
		ApplyContextRouting (ContextRouting::Unavailable);
		contextTransferring = false;
		renderThread = nullptr;
	}

	bool OpenGLBindings::WantsMultiThreaded () {
		return multiThreadedRequested;
	}

	bool OpenGLBindings::CanRender () {
		return !renderThread || contextRouting != ContextRouting::Unavailable;
	}

	void OpenGLBindings::SetContextRouting (bool directContextUsable, bool transferring) {
		contextTransferring = transferring;
		if (directContextUsable) ApplyContextRouting (ContextRouting::Direct);
		else ApplyContextRouting (transferring ? ContextRouting::Unavailable : ContextRouting::Worker);
	}

	void OpenGLBindings::SetMultiThreaded (bool enabled) {
		multiThreadedRequested = enabled;
		if (contextTransferring) return;

		const auto requested = enabled ? ContextRouting::Worker : ContextRouting::Direct;
		if (!renderThread) {
			ApplyContextRouting (requested);
			return;
		}
		if (!renderThread->IsRunning () || contextRouting == requested) return;

		if (!enabled) {
			if (!renderThread->PauseAndReleaseContext (contextSwitchTimeoutMS)) {
				SDL_LogError (SDL_LOG_CATEGORY_RENDER, "Timed out waiting for the GL render thread to release its context");
				return;
			}
			if (renderThread->MakeCurrent ()) {
				ApplyContextRouting (ContextRouting::Direct);
				return;
			}
			const bool workerRecovered = renderThread->ResumeAndAcquireContext (contextSwitchTimeoutMS);
			ApplyContextRouting (workerRecovered ? ContextRouting::Worker : ContextRouting::Unavailable);
			SDL_LogError (SDL_LOG_CATEGORY_RENDER, "Could not move the GL context to the application thread");
			return;
		}

		auto* window = SDL_GL_GetCurrentWindow ();
		if (window && SDL_GL_MakeCurrent (window, nullptr) < 0) {
			SDL_LogError (SDL_LOG_CATEGORY_RENDER, "Could not release the application GL context: %s", SDL_GetError ());
			return;
		}
		if (renderThread->ResumeAndAcquireContext (contextSwitchTimeoutMS)) {
			ApplyContextRouting (ContextRouting::Worker);
			return;
		}
		const bool directRecovered = renderThread->MakeCurrent ();
		ApplyContextRouting (directRecovered ? ContextRouting::Direct : ContextRouting::Unavailable);
		SDL_LogError (SDL_LOG_CATEGORY_RENDER, "Could not move the GL context to the render thread");
	}


	void gc_gl_object (value object) {
		std::lock_guard<std::mutex> lock (gc_gl_mutex);
		auto type = glObjectTypes.find (object);
		if (type == glObjectTypes.end ()) return;

		if (type->second == TYPE_SYNC) {
			auto pointer = glObjectPtrs.find (object);
			if (pointer != glObjectPtrs.end ()) {
				gc_gl_ptr.push_back (pointer->second);
				gc_gl_pending.store (true, std::memory_order_release);
			}
		} else {
			auto id = glObjectIDs.find (object);
			if (id != glObjectIDs.end ()) {
				const GLuint resourceID = id->second;
				if (RemoveGLObjectID (object, type->second, resourceID)) {
					gc_gl_ids.emplace_back (type->second, resourceID);
					gc_gl_pending.store (true, std::memory_order_release);
				}
			}
		}
		glObjectPtrs.erase (object);
		glObjectTypes.erase (type);
	}


	static void DeleteGLObject (GLObjectType type, GLuint id) {
		switch (type) {
			case TYPE_BUFFER:
				if (glIsBuffer (id)) glDeleteBuffers (1, &id);
				break;
			case TYPE_FRAMEBUFFER:
				if (glIsFramebuffer (id)) glDeleteFramebuffers (1, &id);
				break;
			case TYPE_PROGRAM:
				if (glIsProgram (id)) glDeleteProgram (id);
				break;
			#ifdef LIME_GLES3_API
			case TYPE_QUERY:
				if (glIsQuery (id)) glDeleteQueries (1, &id);
				break;
			#endif
			case TYPE_RENDERBUFFER:
				if (glIsRenderbuffer (id)) glDeleteRenderbuffers (1, &id);
				break;
			#ifdef LIME_GLES3_API
			case TYPE_SAMPLER:
				if (glIsSampler (id)) glDeleteSamplers (1, &id);
				break;
			#endif
			case TYPE_SHADER:
				if (glIsShader (id)) glDeleteShader (id);
				break;
			case TYPE_TEXTURE:
				if (glIsTexture (id)) glDeleteTextures (1, &id);
				break;
			#ifdef LIME_GLES3_API
			case TYPE_VERTEX_ARRAY_OBJECT:
				if (glIsVertexArray (id)) glDeleteVertexArrays (1, &id);
				break;
			#endif
			default:
				break;
		}
	}

	void gc_gl_run () {
		if (!gc_gl_pending.load (std::memory_order_acquire)) return;

		std::vector<std::pair<GLObjectType, GLuint>> pendingIDs;
		std::vector<void*> pendingPointers;
		{
			std::lock_guard<std::mutex> lock (gc_gl_mutex);
			pendingIDs.swap (gc_gl_ids);
			pendingPointers.swap (gc_gl_ptr);
			gc_gl_pending.store (false, std::memory_order_release);
		}

		for (const auto& resource : pendingIDs) DeleteGLObject (resource.first, resource.second);
		#ifdef LIME_GLES3_API
		for (auto* pointer : pendingPointers) {
			auto sync = static_cast<GLsync> (pointer);
			if (glIsSync (sync)) glDeleteSync (sync);
		}
		#endif
	}


	#if (defined (HX_LINUX) || defined (HX_WINDOWS) || defined (HX_MACOS)) && !defined (NATIVE_TOOLKIT_SDL_ANGLE) && !defined (RASPBERRYPI)
	void APIENTRY gl_debug_callback (GLenum source, GLenum type, GLuint id, GLenum severity, GLsizei length, const GLchar *message, GLvoid *userParam) {

		puts (message);

	}
	#endif


	void lime_gl_active_texture (int texture) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			// Unit zero is valid without querying the context's texture-unit limit.
			if (!OpenGLBindings::renderThread->RecordActiveTexture (texture == GL_TEXTURE0)) return;
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glActiveTexture (texture);
			});
		} else {
			glActiveTexture (texture);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_active_texture) (int texture) {

		lime_gl_active_texture (texture);

	}


	void lime_gl_attach_shader (int program, int shader) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glAttachShader (program, shader);
			});
		} else {
			glAttachShader (program, shader);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_attach_shader) (int program, int shader) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glAttachShader (program, shader);
			});
		} else {
			glAttachShader (program, shader);
		}

	}


	void lime_gl_begin_query (int target, int query) {

		#ifdef LIME_GLES3_API
		glBeginQuery (target, query);
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_begin_query) (int target, int query) {

		#ifdef LIME_GLES3_API
		glBeginQuery (target, query);
		#endif

	}


	void lime_gl_begin_transform_feedback (int primitiveNode) {

		#ifdef LIME_GLES3_API
		glBeginTransformFeedback (primitiveNode);
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_begin_transform_feedback) (int primitiveNode) {

		#ifdef LIME_GLES3_API
		glBeginTransformFeedback (primitiveNode);
		#endif

	}


	void lime_gl_bind_attrib_location (int program, int index, HxString name) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::string nameStr(name.__s);
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBindAttribLocation (program, index, nameStr.c_str());
			});
		} else {
			glBindAttribLocation (program, index, name.__s);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_bind_attrib_location) (int program, int index, hl_vstring* name) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::string nameStr = name ? (char*)hl_to_utf8(name->bytes) : "";
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBindAttribLocation (program, index, nameStr.c_str());
			});
		} else {
			glBindAttribLocation (program, index, name ? (char*)hl_to_utf8 (name->bytes) : NULL);
		}

	}


	void lime_gl_bind_buffer (int target, int buffer) {

		#ifdef GL_PIXEL_UNPACK_BUFFER
		if (target == GL_PIXEL_UNPACK_BUFFER) s_pixelUnpackBuffer = buffer;
		#else
		if (target == 0x88EC) s_pixelUnpackBuffer = buffer;
		#endif

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBindBuffer (target, buffer);
			});
		} else {
			glBindBuffer (target, buffer);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_bind_buffer) (int target, int buffer) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBindBuffer (target, buffer);
			});
		} else {
			glBindBuffer (target, buffer);
		}

	}


	void lime_gl_bind_buffer_base (int target, int index, int buffer) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBindBufferBase (target, index, buffer);
			});
		} else {
			glBindBufferBase (target, index, buffer);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_bind_buffer_base) (int target, int index, int buffer) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBindBufferBase (target, index, buffer);
			});
		} else {
			glBindBufferBase (target, index, buffer);
		}
		#endif

	}


	void lime_gl_bind_buffer_range (int target, int index, int buffer, double offset, int size) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBindBufferRange (target, index, buffer, (GLintptr)(uintptr_t)offset, size);
			});
		} else {
			glBindBufferRange (target, index, buffer, (GLintptr)(uintptr_t)offset, size);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_bind_buffer_range) (int target, int index, int buffer, double offset, int size) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBindBufferRange (target, index, buffer, (GLintptr)(uintptr_t)offset, size);
			});
		} else {
			glBindBufferRange (target, index, buffer, (GLintptr)(uintptr_t)offset, size);
		}
		#endif

	}


	void lime_gl_bind_framebuffer (int target, int framebuffer) {

		if (!framebuffer) {
			framebuffer = OpenGLBindings::defaultFramebuffer;
		}

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBindFramebuffer (target, framebuffer);
			});
		} else {
			glBindFramebuffer (target, framebuffer);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_bind_framebuffer) (int target, int framebuffer) {

		if (!framebuffer) {
			framebuffer = OpenGLBindings::defaultFramebuffer;
		}

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBindFramebuffer (target, framebuffer);
			});
		} else {
			glBindFramebuffer (target, framebuffer);
		}

	}


	void lime_gl_bind_renderbuffer (int target, int renderbuffer) {

		if (!renderbuffer) {

			renderbuffer = OpenGLBindings::defaultRenderbuffer;

		}

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBindRenderbuffer (target, renderbuffer);
			});
		} else {
			glBindRenderbuffer (target, renderbuffer);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_bind_renderbuffer) (int target, int renderbuffer) {

		if (!renderbuffer) {

			renderbuffer = OpenGLBindings::defaultRenderbuffer;

		}

		glBindRenderbuffer (target, renderbuffer);

	}


	void lime_gl_bind_sampler (int unit, int sampler) {

		#ifdef LIME_GLES3_API
		glBindSampler (unit, sampler);
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_bind_sampler) (int unit, int sampler) {

		#ifdef LIME_GLES3_API
		glBindSampler (unit, sampler);
		#endif

	}


	void lime_gl_bind_texture (int target, int texture) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBindTexture (target, texture);
			});
		} else {
			glBindTexture (target, texture);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_bind_texture) (int target, int texture) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBindTexture (target, texture);
			});
		} else {
			glBindTexture (target, texture);
		}

	}


	void lime_gl_bind_transform_feedback (int target, int transformFeedback) {

		#ifdef LIME_GLES3_API
		glBindTransformFeedback (target, transformFeedback);
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_bind_transform_feedback) (int target, int transformFeedback) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBindTransformFeedback (target, transformFeedback);
			});
		} else {
			glBindTransformFeedback (target, transformFeedback);
		}
		#endif

	}


	void lime_gl_bind_vertex_array (int vertexArray) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBindVertexArray (vertexArray);
			});
		} else {
			glBindVertexArray (vertexArray);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_bind_vertex_array) (int vertexArray) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBindVertexArray (vertexArray);
			});
		} else {
			glBindVertexArray (vertexArray);
		}
		#endif

	}


	void lime_gl_blend_color (float r, float g, float b, float a) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBlendColor (r, g, b, a);
			});
		} else {
			glBlendColor (r, g, b, a);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_blend_color) (float r, float g, float b, float a) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBlendColor (r, g, b, a);
			});
		} else {
			glBlendColor (r, g, b, a);
		}

	}


	void lime_gl_blend_equation (int mode) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBlendEquation (mode);
			});
		} else {
			glBlendEquation (mode);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_blend_equation) (int mode) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBlendEquation (mode);
			});
		} else {
			glBlendEquation (mode);
		}

	}


	void lime_gl_blend_equation_separate (int rgb, int a) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBlendEquationSeparate (rgb, a);
			});
		} else {
			glBlendEquationSeparate (rgb, a);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_blend_equation_separate) (int rgb, int a) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBlendEquationSeparate (rgb, a);
			});
		} else {
			glBlendEquationSeparate (rgb, a);
		}

	}


	void lime_gl_blend_func (int sfactor, int dfactor) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBlendFunc (sfactor, dfactor);
			});
		} else {
			glBlendFunc (sfactor, dfactor);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_blend_func) (int sfactor, int dfactor) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBlendFunc (sfactor, dfactor);
			});
		} else {
			glBlendFunc (sfactor, dfactor);
		}

	}


	void lime_gl_blend_func_separate (int srcRGB, int destRGB, int srcAlpha, int destAlpha) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBlendFuncSeparate (srcRGB, destRGB, srcAlpha, destAlpha);
			});
		} else {
			glBlendFuncSeparate (srcRGB, destRGB, srcAlpha, destAlpha);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_blend_func_separate) (int srcRGB, int destRGB, int srcAlpha, int destAlpha) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glBlendFuncSeparate (srcRGB, destRGB, srcAlpha, destAlpha);
			});
		} else {
			glBlendFuncSeparate (srcRGB, destRGB, srcAlpha, destAlpha);
		}

	}


	void lime_gl_blit_framebuffer (int srcX0, int srcY0, int srcX1, int srcY1, int dstX0, int dstY0, int dstX1, int dstY1, int mask, int filter) {

		#ifdef LIME_GLES3_API
		glBlitFramebuffer (srcX0, srcY0, srcX1, srcY1, dstX0, dstY0, dstX1, dstY1, mask, filter);
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_blit_framebuffer) (int srcX0, int srcY0, int srcX1, int srcY1, int dstX0, int dstY0, int dstX1, int dstY1, int mask, int filter) {

		#ifdef LIME_GLES3_API
		glBlitFramebuffer (srcX0, srcY0, srcX1, srcY1, dstX0, dstY0, dstX1, dstY1, mask, filter);
		#endif

	}


	bool lime_gl_queue_quad_buffer (value batches, int quadCount, int usage) {
		static const bool enabled = QuadBufferUploadEnabled ();
		if (!enabled || !OpenGLBindings::renderThread || !OpenGLBindings::isMultiThreaded || !OpenGLBindings::CanRender ()
			|| quadCount <= 0 || quadCount > (std::numeric_limits<int>::max) () / quadBytes || !val_is_array (batches)) return false;

		try {
			QuadBufferUpload upload;
			const int batchCount = val_array_size (batches);
			int capturedQuads = 0;
			for (int batchIndex = 0; batchIndex < batchCount; ++batchIndex) {
				QuadBufferBatch batch;
				if (!batch.Snapshot (val_array_i (batches, batchIndex), quadCount - capturedQuads)) return false;
				if (batch.Count () == 0) continue;
				capturedQuads += batch.Count ();
				upload.batches.emplace_back (std::move (batch));
			}
			if (capturedQuads != quadCount) return false;

			// Reserve uninitialized output so allocation failure can use the Haxe path.
			upload.vertices.reset (new (std::nothrow) float[quadCount * quadVertexFloats]);
			if (!upload.vertices) return false;
			upload.quadCount = quadCount;
			upload.usage = usage;
			upload.frame = FrameTimeline::CurrentWork ();
			upload.phase = FrameTimeline::IsUpdate () ? "update" : "render";
			return OpenGLBindings::renderThread->PushCommand (std::move (upload));
		} catch (const std::bad_alloc&) {
			return false;
		} catch (const std::length_error&) {
			return false;
		}
	}


	bool lime_gl_queue_triangle_buffer (value batches, int vertexCount, int vertexSize, int usage) {
		return TryQueueMeshUpload<TriangleBufferUpload> ([=] (TriangleBufferUpload& upload) {
			return upload.Snapshot (batches, vertexCount, vertexSize, usage);
		});
	}


	bool lime_gl_queue_tile_buffer (value records, int flags, int usage) {
		return TryQueueMeshUpload<TileBufferUpload> ([=] (TileBufferUpload& upload) {
			return upload.Snapshot (records, flags, usage);
		});
	}


	bool lime_gl_queue_uniform_matrix (int location, int dimension, value values) {
		if (!ShaderInputsWorkerReady ()) return false;
		try {
			UniformMatrixUpload upload;
			return upload.Snapshot (location, dimension, values) && OpenGLBindings::renderThread->PushCommand (std::move (upload));
		} catch (const std::bad_alloc&) {
			return false;
		} catch (const std::length_error&) {
			return false;
		}
	}


	bool lime_gl_queue_projection_matrix (int location, value values, int flags) {
		if (!ShaderInputsWorkerReady ()) return false;
		try {
			ProjectionMatrixUpload upload;
			return upload.Snapshot (location, values, flags) && OpenGLBindings::renderThread->PushCommand (std::move (upload));
		} catch (const std::bad_alloc&) {
			return false;
		} catch (const std::length_error&) {
			return false;
		}
	}


	bool lime_gl_shader_attribute_repetition () {
		return ShaderInputsWorkerReady ();
	}


	value lime_gl_snapshot_shader_params (value segments, value bytes, int byteOffset, int floatCount) {
		if (!ShaderInputsWorkerReady ()) return alloc_null ();
		auto snapshot = CaptureShaderParams (segments, bytes, byteOffset, floatCount);
		if (!snapshot) return alloc_null ();
		try {
			std::unique_ptr<ShaderParamsTicket> holder (new ShaderParamsTicket (std::move (snapshot)));
			const value ticket = alloc_abstract (ShaderParamsTicketKind (), holder.get ());
			if (val_is_null (ticket)) return alloc_null ();
			val_gc (ticket, FinalizeShaderParamsTicket);
			holder.release ();
			return ticket;
		} catch (const std::bad_alloc&) {
			return alloc_null ();
		}
	}


	bool lime_gl_recapture_shader_params (value ticket, value segments, value view, int floatCount) {
		if (!ShaderInputsWorkerReady () || !ValidShaderFloatCount (floatCount) || !val_is_object (view)) return false;
		auto* holder = ShaderParamsTicketFromValue (ticket);
		if (!holder) return false;
		static const int bufferField = val_id ("buffer");
		static const int offsetField = val_id ("byteOffset");
		static const int lengthField = val_id ("byteLength");
		const value offset = val_field (view, offsetField);
		const value length = val_field (view, lengthField);
		if (!val_is_int (offset) || !val_is_int (length) || val_int (length) < floatCount * shaderFloatBytes) return false;
		auto snapshot = CaptureShaderParams (segments, val_field (view, bufferField), val_int (offset), floatCount);
		if (!snapshot) return false;
		holder->snapshot = std::move (snapshot);
		return true;
	}


	bool lime_gl_queue_shader_params (value ticket, int usage) {
		if (!ShaderInputsWorkerReady ()) return false;
		const auto* holder = ShaderParamsTicketFromValue (ticket);
		if (!holder) return false;
		try {
			const ShaderInputTrace trace;
			auto snapshot = holder->snapshot;
			return QueueGLCommand (std::move (snapshot), [=] (const std::shared_ptr<ShaderParamsSnapshot>& input) {
				input->Upload (static_cast<GLenum> (usage), trace);
			});
		} catch (const std::bad_alloc&) {
			return false;
		}
	}


	bool lime_gl_materialize_shader_params (value ticket, value bytes, int byteOffset, int floatCount) {
		const auto* holder = ShaderParamsTicketFromValue (ticket);
		return holder && holder->snapshot->Materialize (bytes, byteOffset, floatCount);
	}


	void lime_gl_buffer_data (int target, int size, double data, int usage) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			auto dataCopy = CopyGLBytes (data, size);
			if (data != 0 && size > 0 && !dataCopy) return;

			QueueGLBuffer (std::move (dataCopy), [=] (const void* dataCopy) {
				glBufferData (target, size, dataCopy, usage);
			});
		} else {
			glBufferData (target, size, (void*)(uintptr_t)data, usage);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_buffer_data) (int target, int size, double data, int usage) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			auto dataCopy = CopyGLBytes (data, size);
			if (data != 0 && size > 0 && !dataCopy) return;

			QueueGLBuffer (std::move (dataCopy), [=] (const void* dataCopy) {
				glBufferData (target, size, dataCopy, usage);
			});
		} else {
			glBufferData (target, size, (void*)(uintptr_t)data, usage);
		}

	}


	void lime_gl_buffer_sub_data (int target, int offset, int size, double data) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			auto dataCopy = CopyGLBytes (data, size);
			if (data != 0 && size > 0 && !dataCopy) return;

			QueueGLBuffer (std::move (dataCopy), [=] (const void* dataCopy) {
				glBufferSubData (target, offset, size, dataCopy);
			});
		} else {
			glBufferSubData (target, offset, size, (void*)(uintptr_t)data);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_buffer_sub_data) (int target, int offset, int size, double data) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			auto dataCopy = CopyGLBytes (data, size);
			if (data != 0 && size > 0 && !dataCopy) return;

			QueueGLBuffer (std::move (dataCopy), [=] (const void* dataCopy) {
				glBufferSubData (target, offset, size, dataCopy);
			});
		} else {
			glBufferSubData (target, offset, size, (void*)(uintptr_t)data);
		}

	}


	int lime_gl_check_framebuffer_status (int target) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int>(__func__, [=] () {
				return glCheckFramebufferStatus (target);
			});
		} else {
			return glCheckFramebufferStatus (target);
		}

	}


	HL_PRIM int HL_NAME(hl_gl_check_framebuffer_status) (int target) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int>(__func__, [=] () {
				return glCheckFramebufferStatus (target);
			});
		} else {
			return glCheckFramebufferStatus (target);
		}

	}


	void lime_gl_clear (int mask) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				gc_gl_run ();
				glClear (mask);
			});
		} else {
			gc_gl_run ();
			glClear (mask);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_clear) (int mask) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				gc_gl_run ();
				glClear (mask);
			});
		} else {
			gc_gl_run ();
			glClear (mask);
		}

	}


	void lime_gl_clear_bufferfi (int buffer, int drawBuffer, float depth, int stencil) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glClearBufferfi (buffer, drawBuffer, depth, stencil);
			});
		} else {
			glClearBufferfi (buffer, drawBuffer, depth, stencil);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_clear_bufferfi) (int buffer, int drawBuffer, float depth, int stencil) {

		#ifdef LIME_GLES3_API
		glClearBufferfi (buffer, drawBuffer, depth, stencil);
		#endif

	}


	void lime_gl_clear_bufferfv (int buffer, int drawBuffer, double data) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[4]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)data, 4 * sizeof(GLfloat));
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glClearBufferfv (buffer, drawBuffer, dataCopy);
			});
		} else {
			glClearBufferfv (buffer, drawBuffer, (GLfloat*)(uintptr_t)data);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_clear_bufferfv) (int buffer, int drawBuffer, double data) {

		#ifdef LIME_GLES3_API
		glClearBufferfv (buffer, drawBuffer, (GLfloat*)(uintptr_t)data);
		#endif

	}


	void lime_gl_clear_bufferiv (int buffer, int drawBuffer, double data) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::unique_ptr<GLint[]> dataCopy (new GLint[4]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)data, 4 * sizeof(GLint));
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLint* dataCopy) {
				glClearBufferiv (buffer, drawBuffer, dataCopy);
			});
		} else {
			glClearBufferiv (buffer, drawBuffer, (GLint*)(uintptr_t)data);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_clear_bufferiv) (int buffer, int drawBuffer, double data) {

		#ifdef LIME_GLES3_API
		glClearBufferiv (buffer, drawBuffer, (GLint*)(uintptr_t)data);
		#endif

	}


	void lime_gl_clear_bufferuiv (int buffer, int drawBuffer, double data) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::unique_ptr<GLuint[]> dataCopy (new GLuint[4]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)data, 4 * sizeof(GLuint));
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLuint* dataCopy) {
				glClearBufferuiv (buffer, drawBuffer, dataCopy);
			});
		} else {
			glClearBufferuiv (buffer, drawBuffer, (GLuint*)(uintptr_t)data);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_clear_bufferuiv) (int buffer, int drawBuffer, double data) {

		#ifdef LIME_GLES3_API
		glClearBufferuiv (buffer, drawBuffer, (GLuint*)(uintptr_t)data);
		#endif

	}


	void lime_gl_clear_color (float red, float green, float blue, float alpha) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glClearColor (red, green, blue, alpha);
			});
		} else {
			glClearColor (red, green, blue, alpha);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_clear_color) (float red, float green, float blue, float alpha) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glClearColor (red, green, blue, alpha);
			});
		} else {
			glClearColor (red, green, blue, alpha);
		}

	}


	void lime_gl_clear_depthf (float depth) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				#ifdef LIME_GLES
				glClearDepthf (depth);
				#else
				glClearDepth (depth);
				#endif
			});
		} else {
			#ifdef LIME_GLES
			glClearDepthf (depth);
			#else
			glClearDepth (depth);
			#endif
		}

	}


	HL_PRIM void HL_NAME(hl_gl_clear_depthf) (float depth) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				#ifdef LIME_GLES
				glClearDepthf (depth);
				#else
				glClearDepth (depth);
				#endif
			});
		} else {
			#ifdef LIME_GLES
			glClearDepthf (depth);
			#else
			glClearDepth (depth);
			#endif
		}

	}


	void lime_gl_clear_stencil (int stencil) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glClearStencil (stencil);
			});
		} else {
			glClearStencil (stencil);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_clear_stencil) (int stencil) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glClearStencil (stencil);
			});
		} else {
			glClearStencil (stencil);
		}

	}


	int lime_gl_client_wait_sync (value sync, int flags, int timeoutA, int timeoutB) {

		#ifdef LIME_GLES3_API
		GLuint64 timeout = (GLuint64) timeoutA << 32 | timeoutB;
		return glClientWaitSync ((GLsync)val_data (sync), flags, timeout);
		#else
		return 0;
		#endif

	}


	HL_PRIM int HL_NAME(hl_gl_client_wait_sync) (HL_CFFIPointer* sync, int flags, int timeoutA, int timeoutB) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int> (__func__, [=] () {
				GLuint64 timeout = (GLuint64) timeoutA << 32 | timeoutB;
				return glClientWaitSync ((GLsync)sync->ptr, flags, timeout);
			});
		} else {
			GLuint64 timeout = (GLuint64) timeoutA << 32 | timeoutB;
			return glClientWaitSync ((GLsync)sync->ptr, flags, timeout);
		}
		#else
		return 0;
		#endif

	}


	void lime_gl_color_mask (bool red, bool green, bool blue, bool alpha) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glColorMask (red, green, blue, alpha);
			});
		} else {
			glColorMask (red, green, blue, alpha);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_color_mask) (bool red, bool green, bool blue, bool alpha) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glColorMask (red, green, blue, alpha);
			});
		} else {
			glColorMask (red, green, blue, alpha);
		}

	}


	void lime_gl_compile_shader (int shader) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glCompileShader (shader);
				GLint status;
				glGetShaderiv(shader, GL_COMPILE_STATUS, &status);
				//printf("[GL] glCompileShader shader %d status: %d\n", shader, status);
				if (status == 0) {
					GLint logLen;
					glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &logLen);
					if (logLen > 0) {
						char* log = new char[logLen];
						glGetShaderInfoLog(shader, logLen, 0, log);
						printf("[GL] Shader Compile Log: %s\n", log);
						delete[] log;
					}
				}
			});
		} else {
			glCompileShader (shader);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_compile_shader) (int shader) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glCompileShader (shader);
				GLint status;
				glGetShaderiv(shader, GL_COMPILE_STATUS, &status);
				if (status == 0) {
					GLint logLen;
					glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &logLen);
					if (logLen > 0) {
						char* log = new char[logLen];
						glGetShaderInfoLog(shader, logLen, 0, log);
						printf("[GL] Shader Compile Log: %s\n", log);
						delete[] log;
					}
				}
			});
		} else {
			glCompileShader (shader);
		}

	}


	void lime_gl_compressed_tex_image_2d (int target, int level, int internalformat, int width, int height, int border, int imageSize, double data) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			auto dataCopy = CopyGLBytes (data, imageSize);
			if (data != 0 && imageSize > 0 && !dataCopy) return;
			
			QueueGLBuffer (std::move (dataCopy), [=] (const void* dataCopy) {
				glCompressedTexImage2D (target, level, internalformat, width, height, border, imageSize, dataCopy);
			});
		} else {
			glCompressedTexImage2D (target, level, internalformat, width, height, border, imageSize, (void*)(uintptr_t)data);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_compressed_tex_image_2d) (int target, int level, int internalformat, int width, int height, int border, int imageSize, double data) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			auto dataCopy = CopyGLBytes (data, imageSize);
			if (data != 0 && imageSize > 0 && !dataCopy) return;
			
			QueueGLBuffer (std::move (dataCopy), [=] (const void* dataCopy) {
				glCompressedTexImage2D (target, level, internalformat, width, height, border, imageSize, dataCopy);
			});
		} else {
			glCompressedTexImage2D (target, level, internalformat, width, height, border, imageSize, (void*)(uintptr_t)data);
		}

	}


	void lime_gl_compressed_tex_image_3d (int target, int level, int internalformat, int width, int height, int depth, int border, int imageSize, double data) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			auto dataCopy = CopyGLBytes (data, imageSize);
			if (data != 0 && imageSize > 0 && !dataCopy) return;
			
			QueueGLBuffer (std::move (dataCopy), [=] (const void* dataCopy) {
				glCompressedTexImage3D (target, level, internalformat, width, height, depth, border, imageSize, dataCopy);
			});
		} else {
			glCompressedTexImage3D (target, level, internalformat, width, height, depth, border, imageSize, (void*)(uintptr_t)data);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_compressed_tex_image_3d) (int target, int level, int internalformat, int width, int height, int depth, int border, int imageSize, double data) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			auto dataCopy = CopyGLBytes (data, imageSize);
			if (data != 0 && imageSize > 0 && !dataCopy) return;
			
			QueueGLBuffer (std::move (dataCopy), [=] (const void* dataCopy) {
				glCompressedTexImage3D (target, level, internalformat, width, height, depth, border, imageSize, dataCopy);
			});
		} else {
			glCompressedTexImage3D (target, level, internalformat, width, height, depth, border, imageSize, (void*)(uintptr_t)data);
		}
		#endif

	}


	void lime_gl_compressed_tex_sub_image_2d (int target, int level, int xoffset, int yoffset, int width, int height, int format, int imageSize, double data) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			auto dataCopy = CopyGLBytes (data, imageSize);
			if (data != 0 && imageSize > 0 && !dataCopy) return;
			
			QueueGLBuffer (std::move (dataCopy), [=] (const void* dataCopy) {
				glCompressedTexSubImage2D (target, level, xoffset, yoffset, width, height, format, imageSize, dataCopy);
			});
		} else {
			glCompressedTexSubImage2D (target, level, xoffset, yoffset, width, height, format, imageSize, (void*)(uintptr_t)data);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_compressed_tex_sub_image_2d) (int target, int level, int xoffset, int yoffset, int width, int height, int format, int imageSize, double data) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			auto dataCopy = CopyGLBytes (data, imageSize);
			if (data != 0 && imageSize > 0 && !dataCopy) return;
			
			QueueGLBuffer (std::move (dataCopy), [=] (const void* dataCopy) {
				glCompressedTexSubImage2D (target, level, xoffset, yoffset, width, height, format, imageSize, dataCopy);
			});
		} else {
			glCompressedTexSubImage2D (target, level, xoffset, yoffset, width, height, format, imageSize, (void*)(uintptr_t)data);
		}

	}


	void lime_gl_compressed_tex_sub_image_3d (int target, int level, int xoffset, int yoffset, int zoffset, int width, int height, int depth, int format, int imageSize, double data) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			auto dataCopy = CopyGLBytes (data, imageSize);
			if (data != 0 && imageSize > 0 && !dataCopy) return;
			
			QueueGLBuffer (std::move (dataCopy), [=] (const void* dataCopy) {
				glCompressedTexSubImage3D (target, level, xoffset, yoffset, zoffset, width, height, depth, format, imageSize, dataCopy);
			});
		} else {
			glCompressedTexSubImage3D (target, level, xoffset, yoffset, zoffset, width, height, depth, format, imageSize, (void*)(uintptr_t)data);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_compressed_tex_sub_image_3d) (int target, int level, int xoffset, int yoffset, int zoffset, int width, int height, int depth, int format, int imageSize, double data) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			auto dataCopy = CopyGLBytes (data, imageSize);
			if (data != 0 && imageSize > 0 && !dataCopy) return;
			
			QueueGLBuffer (std::move (dataCopy), [=] (const void* dataCopy) {
				glCompressedTexSubImage3D (target, level, xoffset, yoffset, zoffset, width, height, depth, format, imageSize, dataCopy);
			});
		} else {
			glCompressedTexSubImage3D (target, level, xoffset, yoffset, zoffset, width, height, depth, format, imageSize, (void*)(uintptr_t)data);
		}
		#endif

	}


	void lime_gl_copy_buffer_sub_data (int readTarget, int writeTarget, double readOffset, double writeOffset, int size) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glCopyBufferSubData (readTarget, writeTarget, (GLintptr)(uintptr_t)readOffset, (GLintptr)(uintptr_t)writeOffset, size);
			});
		} else {
			glCopyBufferSubData (readTarget, writeTarget, (GLintptr)(uintptr_t)readOffset, (GLintptr)(uintptr_t)writeOffset, size);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_copy_buffer_sub_data) (int readTarget, int writeTarget, double readOffset, double writeOffset, int size) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glCopyBufferSubData (readTarget, writeTarget, (GLintptr)(uintptr_t)readOffset, (GLintptr)(uintptr_t)writeOffset, size);
			});
		} else {
			glCopyBufferSubData (readTarget, writeTarget, (GLintptr)(uintptr_t)readOffset, (GLintptr)(uintptr_t)writeOffset, size);
		}
		#endif

	}


	void lime_gl_copy_tex_image_2d (int target, int level, int internalformat, int x, int y, int width, int height, int border) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glCopyTexImage2D (target, level, internalformat, x, y, width, height, border);
			});
		} else {
			glCopyTexImage2D (target, level, internalformat, x, y, width, height, border);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_copy_tex_image_2d) (int target, int level, int internalformat, int x, int y, int width, int height, int border) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glCopyTexImage2D (target, level, internalformat, x, y, width, height, border);
			});
		} else {
			glCopyTexImage2D (target, level, internalformat, x, y, width, height, border);
		}

	}


	void lime_gl_copy_tex_sub_image_2d (int target, int level, int xoffset, int yoffset, int x, int y, int width, int height) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glCopyTexSubImage2D (target, level, xoffset, yoffset, x, y, width, height);
			});
		} else {
			glCopyTexSubImage2D (target, level, xoffset, yoffset, x, y, width, height);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_copy_tex_sub_image_2d) (int target, int level, int xoffset, int yoffset, int x, int y, int width, int height) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glCopyTexSubImage2D (target, level, xoffset, yoffset, x, y, width, height);
			});
		} else {
			glCopyTexSubImage2D (target, level, xoffset, yoffset, x, y, width, height);
		}

	}


	void lime_gl_copy_tex_sub_image_3d (int target, int level, int xoffset, int yoffset, int zoffset, int x, int y, int width, int height) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glCopyTexSubImage3D (target, level, xoffset, yoffset, zoffset, x, y, width, height);
			});
		} else {
			glCopyTexSubImage3D (target, level, xoffset, yoffset, zoffset, x, y, width, height);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_copy_tex_sub_image_3d) (int target, int level, int xoffset, int yoffset, int zoffset, int x, int y, int width, int height) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glCopyTexSubImage3D (target, level, xoffset, yoffset, zoffset, x, y, width, height);
			});
		} else {
			glCopyTexSubImage3D (target, level, xoffset, yoffset, zoffset, x, y, width, height);
		}
		#endif

	}


	namespace {
		int CreateBufferName (const char* operation) {
			const auto generate = [] () {
				GLuint id = 0;
				glGenBuffers (1, &id);
				return id;
			};

			auto* thread = OpenGLBindings::renderThread;
			if (!thread || !OpenGLBindings::isMultiThreaded) return generate ();
			const auto available = thread->TakeBufferName ();
			if (available != 0) return available;
			return thread->RunCommandAndWait<int> (operation, generate);
		}
	}


	int lime_gl_create_buffer () {

		return CreateBufferName (__func__);

	}


	HL_PRIM int HL_NAME(hl_gl_create_buffer) () {

		return CreateBufferName (__func__);

	}


	int lime_gl_create_framebuffer () {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int> (__func__, [] () {
				GLuint id = 0;
				glGenFramebuffers (1, &id);
				return id;
			});
		} else {
			GLuint id = 0;
			glGenFramebuffers (1, &id);
			return id;
		}

	}


	HL_PRIM int HL_NAME(hl_gl_create_framebuffer) () {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int> (__func__, [] () {
				GLuint id = 0;
				glGenFramebuffers (1, &id);
				return id;
			});
		} else {
			GLuint id = 0;
			glGenFramebuffers (1, &id);
			return id;
		}

	}


	int lime_gl_create_program () {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int> (__func__, [] () {
				int pid = glCreateProgram ();
				//printf("[GL] glCreateProgram: %d\n", pid);
				return pid;
			});
		} else {
			return glCreateProgram ();
		}

	}


	HL_PRIM int HL_NAME(hl_gl_create_program) () {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int> (__func__, [] () {
				return glCreateProgram ();
			});
		} else {
			return glCreateProgram ();
		}

	}


	int lime_gl_create_query () {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int> (__func__, [] () {
				GLuint id = 0;
				#ifdef LIME_GLES3_API
				glGenQueries (1, &id);
				#endif
				return id;
			});
		} else {
			GLuint id = 0;
			#ifdef LIME_GLES3_API
			glGenQueries (1, &id);
			#endif
			return id;
		}

	}


	HL_PRIM int HL_NAME(hl_gl_create_query) () {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int> (__func__, [] () {
				GLuint id = 0;
				#ifdef LIME_GLES3_API
				glGenQueries (1, &id);
				#endif
				return id;
			});
		} else {
			GLuint id = 0;
			#ifdef LIME_GLES3_API
			glGenQueries (1, &id);
			#endif
			return id;
		}

	}


	int lime_gl_create_renderbuffer () {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int> (__func__, [] () {
				GLuint id = 0;
				glGenRenderbuffers (1, &id);
				return id;
			});
		} else {
			GLuint id = 0;
			glGenRenderbuffers (1, &id);
			return id;
		}

	}


	HL_PRIM int HL_NAME(hl_gl_create_renderbuffer) () {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int> (__func__, [] () {
				GLuint id = 0;
				glGenRenderbuffers (1, &id);
				return id;
			});
		} else {
			GLuint id = 0;
			glGenRenderbuffers (1, &id);
			return id;
		}

	}


	int lime_gl_create_sampler () {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int> (__func__, [] () {
				GLuint id = 0;
				#ifdef LIME_GLES3_API
				glGenSamplers (1, &id);
				#endif
				return id;
			});
		} else {
			GLuint id = 0;
			#ifdef LIME_GLES3_API
			glGenSamplers (1, &id);
			#endif
			return id;
		}

	}


	HL_PRIM int HL_NAME(hl_gl_create_sampler) () {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int> (__func__, [] () {
				GLuint id = 0;
				#ifdef LIME_GLES3_API
				glGenSamplers (1, &id);
				#endif
				return id;
			});
		} else {
			GLuint id = 0;
			#ifdef LIME_GLES3_API
			glGenSamplers (1, &id);
			#endif
			return id;
		}

	}


	int lime_gl_create_shader (int type) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int> (__func__, [=] () {
				return glCreateShader (type);
			});
		} else {
			return glCreateShader (type);
		}

	}


	HL_PRIM int HL_NAME(hl_gl_create_shader) (int type) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int> (__func__, [=] () {
				return glCreateShader (type);
			});
		} else {
			return glCreateShader (type);
		}

	}


	namespace {
		int CreateTextureName (const char* operation) {
			const auto generate = [] () {
				GLuint id = 0;
				glGenTextures (1, &id);
				return id;
			};

			auto* thread = OpenGLBindings::renderThread;
			if (!thread || !OpenGLBindings::isMultiThreaded) return generate ();
			const auto available = thread->TakeTextureName ();
			if (available != 0) return available;
			return thread->RunCommandAndWait<int> (operation, generate);
		}
	}


	int lime_gl_create_texture () {

		return CreateTextureName (__func__);

	}


	HL_PRIM int HL_NAME(hl_gl_create_texture) () {

		return CreateTextureName (__func__);

	}


	int lime_gl_create_transform_feedback () {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int> (__func__, [] () {
				GLuint id = 0;
				#ifdef LIME_GLES3_API
				glGenTransformFeedbacks (1, &id);
				#endif
				return id;
			});
		} else {
			GLuint id = 0;
			#ifdef LIME_GLES3_API
			glGenTransformFeedbacks (1, &id);
			#endif
			return id;
		}

	}


	HL_PRIM int HL_NAME(hl_gl_create_transform_feedback) () {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int> (__func__, [] () {
				GLuint id = 0;
				#ifdef LIME_GLES3_API
				glGenTransformFeedbacks (1, &id);
				#endif
				return id;
			});
		} else {
			GLuint id = 0;
			#ifdef LIME_GLES3_API
			glGenTransformFeedbacks (1, &id);
			#endif
			return id;
		}

	}


	int lime_gl_create_vertex_array () {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int> (__func__, [] () {
				GLuint id = 0;
				#ifdef LIME_GLES3_API
				glGenVertexArrays (1, &id);
				#endif
				return id;
			});
		} else {
			GLuint id = 0;
			#ifdef LIME_GLES3_API
			glGenVertexArrays (1, &id);
			#endif
			return id;
		}

	}


	HL_PRIM int HL_NAME(hl_gl_create_vertex_array) () {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int> (__func__, [] () {
				GLuint id = 0;
				#ifdef LIME_GLES3_API
				glGenVertexArrays (1, &id);
				#endif
				return id;
			});
		} else {
			GLuint id = 0;
			#ifdef LIME_GLES3_API
			glGenVertexArrays (1, &id);
			#endif
			return id;
		}

	}


	void lime_gl_cull_face (int mode) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glCullFace (mode);
			});
		} else {
			glCullFace (mode);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_cull_face) (int mode) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glCullFace (mode);
			});
		} else {
			glCullFace (mode);
		}

	}


	void lime_gl_delete_buffer (int buffer) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDeleteBuffers (1, (GLuint*)&buffer);
			});
		} else {
			glDeleteBuffers (1, (GLuint*)&buffer);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_delete_buffer) (int buffer) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDeleteBuffers (1, (GLuint*)&buffer);
			});
		} else {
			glDeleteBuffers (1, (GLuint*)&buffer);
		}

	}


	void lime_gl_delete_framebuffer (int framebuffer) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDeleteFramebuffers (1, (GLuint*)&framebuffer);
			});
		} else {
			glDeleteFramebuffers (1, (GLuint*)&framebuffer);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_delete_framebuffer) (int framebuffer) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDeleteFramebuffers (1, (GLuint*)&framebuffer);
			});
		} else {
			glDeleteFramebuffers (1, (GLuint*)&framebuffer);
		}

	}


	void lime_gl_delete_program (int program) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDeleteProgram (program);
			});
		} else {
			glDeleteProgram (program);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_delete_program) (int program) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDeleteProgram (program);
			});
		} else {
			glDeleteProgram (program);
		}

	}


	void lime_gl_delete_query (int query) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDeleteQueries (1, (GLuint*)&query);
			});
		} else {
			glDeleteQueries (1, (GLuint*)&query);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_delete_query) (int query) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDeleteQueries (1, (GLuint*)&query);
			});
		} else {
			glDeleteQueries (1, (GLuint*)&query);
		}
		#endif

	}


	void lime_gl_delete_renderbuffer (int renderbuffer) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDeleteRenderbuffers (1, (GLuint*)&renderbuffer);
			});
		} else {
			glDeleteRenderbuffers (1, (GLuint*)&renderbuffer);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_delete_renderbuffer) (int renderbuffer) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDeleteRenderbuffers (1, (GLuint*)&renderbuffer);
			});
		} else {
			glDeleteRenderbuffers (1, (GLuint*)&renderbuffer);
		}

	}


	void lime_gl_delete_sampler (int sampler) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDeleteSamplers (1, (GLuint*)&sampler);
			});
		} else {
			glDeleteSamplers (1, (GLuint*)&sampler);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_delete_sampler) (int sampler) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDeleteSamplers (1, (GLuint*)&sampler);
			});
		} else {
			glDeleteSamplers (1, (GLuint*)&sampler);
		}
		#endif

	}


	void lime_gl_delete_shader (int shader) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDeleteShader (shader);
			});
		} else {
			glDeleteShader (shader);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_delete_shader) (int shader) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDeleteShader (shader);
			});
		} else {
			glDeleteShader (shader);
		}

	}


	void lime_gl_delete_sync (value sync) {

		#ifdef LIME_GLES3_API
		if (val_is_null (sync)) return;
		if (!DeregisterGLObject (sync)) return;
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			GLsync s = (GLsync)val_data (sync);
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDeleteSync (s);
			});
		} else {
			glDeleteSync ((GLsync)val_data (sync));
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_delete_sync) (HL_CFFIPointer* sync) {

		#ifdef LIME_GLES3_API
		if (!sync) return;
		if (!DeregisterGLObject (sync)) return;
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			GLsync s = (GLsync)sync->ptr;
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDeleteSync (s);
			});
		} else {
			glDeleteSync ((GLsync)sync->ptr);
		}
		#endif

	}


	void lime_gl_delete_texture (int texture) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDeleteTextures (1, (GLuint*)&texture);
			});
		} else {
			glDeleteTextures (1, (GLuint*)&texture);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_delete_texture) (int texture) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDeleteTextures (1, (GLuint*)&texture);
			});
		} else {
			glDeleteTextures (1, (GLuint*)&texture);
		}

	}


	void lime_gl_delete_transform_feedback (int transformFeedback) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDeleteTransformFeedbacks (1, (GLuint*)&transformFeedback);
			});
		} else {
			glDeleteTransformFeedbacks (1, (GLuint*)&transformFeedback);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_delete_transform_feedback) (int transformFeedback) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDeleteTransformFeedbacks (1, (GLuint*)&transformFeedback);
			});
		} else {
			glDeleteTransformFeedbacks (1, (GLuint*)&transformFeedback);
		}
		#endif

	}


	void lime_gl_delete_vertex_array (int vertexArray) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDeleteVertexArrays (1, (GLuint*)&vertexArray);
			});
		} else {
			glDeleteVertexArrays (1, (GLuint*)&vertexArray);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_delete_vertex_array) (int vertexArray) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDeleteVertexArrays (1, (GLuint*)&vertexArray);
			});
		} else {
			glDeleteVertexArrays (1, (GLuint*)&vertexArray);
		}
		#endif

	}


	void lime_gl_depth_func (int func) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDepthFunc (func);
			});
		} else {
			glDepthFunc (func);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_depth_func) (int func) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDepthFunc (func);
			});
		} else {
			glDepthFunc (func);
		}

	}


	void lime_gl_depth_mask (bool flag) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDepthMask (flag);
			});
		} else {
			glDepthMask (flag);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_depth_mask) (bool flag) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDepthMask (flag);
			});
		} else {
			glDepthMask (flag);
		}

	}


	void lime_gl_depth_rangef (float zNear, float zFar) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				#ifdef LIME_GLES
				glDepthRangef (zNear, zFar);
				#else
				glDepthRange (zNear, zFar);
				#endif
			});
		} else {
			#ifdef LIME_GLES
			glDepthRangef (zNear, zFar);
			#else
			glDepthRange (zNear, zFar);
			#endif
		}

	}


	HL_PRIM void HL_NAME(hl_gl_depth_rangef) (float zNear, float zFar) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				#ifdef LIME_GLES
				glDepthRangef (zNear, zFar);
				#else
				glDepthRange (zNear, zFar);
				#endif
			});
		} else {
			#ifdef LIME_GLES
			glDepthRangef (zNear, zFar);
			#else
			glDepthRange (zNear, zFar);
			#endif
		}

	}


	void lime_gl_detach_shader (int program, int shader) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDetachShader (program, shader);
			});
		} else {
			glDetachShader (program, shader);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_detach_shader) (int program, int shader) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDetachShader (program, shader);
			});
		} else {
			glDetachShader (program, shader);
		}

	}


	void lime_gl_disable (int cap) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDisable (cap);
			});
		} else {
			glDisable (cap);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_disable) (int cap) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDisable (cap);
			});
		} else {
			glDisable (cap);
		}

	}


	void lime_gl_disable_vertex_attrib_array (int index) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDisableVertexAttribArray (index);
			});
		} else {
			glDisableVertexAttribArray (index);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_disable_vertex_attrib_array) (int index) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDisableVertexAttribArray (index);
			});
		} else {
			glDisableVertexAttribArray (index);
		}

	}


	void lime_gl_draw_arrays (int mode, int first, int count) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDrawArrays (mode, first, count);
			});
		} else {
			glDrawArrays (mode, first, count);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_draw_arrays) (int mode, int first, int count) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDrawArrays (mode, first, count);
			});
		} else {
			glDrawArrays (mode, first, count);
		}

	}


	void lime_gl_draw_arrays_instanced (int mode, int first, int count, int instanceCount) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDrawArraysInstanced (mode, first, count, instanceCount);
			});
		} else {
			glDrawArraysInstanced (mode, first, count, instanceCount);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_draw_arrays_instanced) (int mode, int first, int count, int instanceCount) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDrawArraysInstanced (mode, first, count, instanceCount);
			});
		} else {
			glDrawArraysInstanced (mode, first, count, instanceCount);
		}
		#endif

	}


	void lime_gl_draw_buffers (value buffers) {

		#ifdef LIME_GLES3_API
		GLsizei size = val_array_size (buffers);
		std::unique_ptr<GLenum[]> dataCopy (new GLenum[size]);

		for (int i = 0; i < size; i++) {

			dataCopy[i] = val_int (val_array_i (buffers, i));

		}

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			QueueGLBuffer (std::move (dataCopy), [=] (const GLenum* dataCopy) {
				glDrawBuffers (size, dataCopy);
			});
		} else {
			glDrawBuffers (size, dataCopy.get ());
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_draw_buffers) (hl_varray* buffers) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			GLsizei size = buffers->size;
			std::unique_ptr<GLenum[]> dataCopy (new GLenum[size]);
			memcpy(dataCopy.get (), (GLenum*)hl_aptr (buffers, int), size * sizeof(GLenum));
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLenum* dataCopy) {
				glDrawBuffers (size, dataCopy);
			});
		} else {
			GLsizei size = buffers->size;
			glDrawBuffers (size, (GLenum*)hl_aptr (buffers, int));
		}
		#endif

	}


	void lime_gl_draw_elements (int mode, int count, int type, double offset) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDrawElements (mode, count, type, (void*)(uintptr_t)offset);
			});
		} else {
			glDrawElements (mode, count, type, (void*)(uintptr_t)offset);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_draw_elements) (int mode, int count, int type, double offset) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDrawElements (mode, count, type, (void*)(uintptr_t)offset);
			});
		} else {
			glDrawElements (mode, count, type, (void*)(uintptr_t)offset);
		}

	}


	void lime_gl_draw_elements_instanced (int mode, int count, int type, double offset, int instanceCount) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDrawElementsInstanced (mode, count, type, (void*)(uintptr_t)offset, instanceCount);
			});
		} else {
			glDrawElementsInstanced (mode, count, type, (void*)(uintptr_t)offset, instanceCount);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_draw_elements_instanced) (int mode, int count, int type, double offset, int instanceCount) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDrawElementsInstanced (mode, count, type, (void*)(uintptr_t)offset, instanceCount);
			});
		} else {
			glDrawElementsInstanced (mode, count, type, (void*)(uintptr_t)offset, instanceCount);
		}
		#endif

	}


	void lime_gl_draw_range_elements (int mode, int start, int end, int count, int type, double offset) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDrawRangeElements (mode, start, end, count, type, (void*)(uintptr_t)offset);
			});
		} else {
			glDrawRangeElements (mode, start, end, count, type, (void*)(uintptr_t)offset);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_draw_range_elements) (int mode, int start, int end, int count, int type, double offset) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glDrawRangeElements (mode, start, end, count, type, (void*)(uintptr_t)offset);
			});
		} else {
			glDrawRangeElements (mode, start, end, count, type, (void*)(uintptr_t)offset);
		}
		#endif

	}


	void lime_gl_enable (int cap) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glEnable (cap);
			});
		} else {
			glEnable (cap);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_enable) (int cap) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glEnable (cap);
			});
		} else {
			glEnable (cap);
		}

	}


	void lime_gl_enable_vertex_attrib_array (int index) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glEnableVertexAttribArray (index);
			});
		} else {
			glEnableVertexAttribArray (index);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_enable_vertex_attrib_array) (int index) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glEnableVertexAttribArray (index);
			});
		} else {
			glEnableVertexAttribArray (index);
		}

	}


	void lime_gl_end_query (int target) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glEndQuery (target);
			});
		} else {
			glEndQuery (target);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_end_query) (int target) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glEndQuery (target);
			});
		} else {
			glEndQuery (target);
		}
		#endif

	}


	void lime_gl_end_transform_feedback () {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glEndTransformFeedback ();
			});
		} else {
			glEndTransformFeedback ();
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_end_transform_feedback) () {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glEndTransformFeedback ();
			});
		} else {
			glEndTransformFeedback ();
		}
		#endif

	}


	#ifdef LIME_GLES3_API
	static void RegisterSync (void* handle, GLsync sync) {
		std::lock_guard<std::mutex> lock (gc_gl_mutex);
		glObjectPtrs[handle] = sync;
		glObjectTypes[handle] = TYPE_SYNC;
	}

	static GLsync CreateSync (const char* operation, int condition, int flags) {
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<GLsync> (operation, [=] () {
				return glFenceSync (condition, flags);
			});
		}
		return glFenceSync (condition, flags);
	}
	#endif

	value lime_gl_fence_sync (int condition, int flags) {
		#ifdef LIME_GLES3_API
		GLsync result = CreateSync (__func__, condition, flags);
		if (result) {
			value handle = CFFIPointer (result, gc_gl_object);
			RegisterSync (handle, result);
			return handle;
		}
		#endif
		return alloc_null ();
	}


	HL_PRIM HL_CFFIPointer* HL_NAME(hl_gl_fence_sync) (int condition, int flags) {
		#ifdef LIME_GLES3_API
		GLsync result = CreateSync (__func__, condition, flags);
		if (result) {
			auto* handle = HLCFFIPointer (result, (hl_finalizer)gc_gl_object);
			RegisterSync (handle, result);
			return handle;
		}
		#endif
		return nullptr;
	}


	void lime_gl_finish () {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glFinish ();
			});
		} else {
			glFinish ();
		}

	}


	HL_PRIM void HL_NAME(hl_gl_finish) () {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glFinish ();
			});
		} else {
			glFinish ();
		}

	}


	void lime_gl_flush () {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glFlush ();
			});
		} else {
			glFlush ();
		}

	}


	HL_PRIM void HL_NAME(hl_gl_flush) () {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glFlush ();
			});
		} else {
			glFlush ();
		}

	}


	void lime_gl_framebuffer_renderbuffer (int target, int attachment, int renderbuffertarget, int renderbuffer) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glFramebufferRenderbuffer (target, attachment, renderbuffertarget, renderbuffer);
			});
		} else {
			glFramebufferRenderbuffer (target, attachment, renderbuffertarget, renderbuffer);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_framebuffer_renderbuffer) (int target, int attachment, int renderbuffertarget, int renderbuffer) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glFramebufferRenderbuffer (target, attachment, renderbuffertarget, renderbuffer);
			});
		} else {
			glFramebufferRenderbuffer (target, attachment, renderbuffertarget, renderbuffer);
		}

	}


	void lime_gl_framebuffer_texture2D (int target, int attachment, int textarget, int texture, int level) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glFramebufferTexture2D (target, attachment, textarget, texture, level);
			});
		} else {
			glFramebufferTexture2D (target, attachment, textarget, texture, level);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_framebuffer_texture2D) (int target, int attachment, int textarget, int texture, int level) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glFramebufferTexture2D (target, attachment, textarget, texture, level);
			});
		} else {
			glFramebufferTexture2D (target, attachment, textarget, texture, level);
		}

	}


	void lime_gl_framebuffer_texture_layer (int target, int attachment, int texture, int level, int layer) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glFramebufferTextureLayer (target, attachment, texture, level, layer);
			});
		} else {
			glFramebufferTextureLayer (target, attachment, texture, level, layer);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_framebuffer_texture_layer) (int target, int attachment, int texture, int level, int layer) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glFramebufferTextureLayer (target, attachment, texture, level, layer);
			});
		} else {
			glFramebufferTextureLayer (target, attachment, texture, level, layer);
		}
		#endif

	}


	void lime_gl_front_face (int face) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glFrontFace (face);
			});
		} else {
			glFrontFace (face);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_front_face) (int face) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glFrontFace (face);
			});
		} else {
			glFrontFace (face);
		}

	}


	void lime_gl_generate_mipmap (int target) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glGenerateMipmap (target);
			});
		} else {
			glGenerateMipmap (target);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_generate_mipmap) (int target) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glGenerateMipmap (target);
			});
		} else {
			glGenerateMipmap (target);
		}

	}


	value lime_gl_get_active_attrib (int program, int index) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			struct AttribInfo {
				GLsizei size;
				GLenum type;
				std::string name;
			};

			AttribInfo info = OpenGLBindings::renderThread->RunCommandAndWait<AttribInfo>(__func__, [=] () {
				std::string buffer (GL_ACTIVE_ATTRIBUTE_MAX_LENGTH, 0);
				GLsizei outLen = 0;
				GLsizei size = 0;
				GLenum type = 0;

				glGetActiveAttrib (program, index, GL_ACTIVE_ATTRIBUTE_MAX_LENGTH, &outLen, &size, &type, &buffer[0]);
				buffer.resize (outLen);
				
				return AttribInfo{size, type, buffer};
			});

			value result = alloc_empty_object ();
			alloc_field (result, val_id ("size"), alloc_int (info.size));
			alloc_field (result, val_id ("type"), alloc_int (info.type));
			alloc_field (result, val_id ("name"), alloc_string (info.name.c_str ()));
			return result;

		} else {
			value result = alloc_empty_object ();

			std::string buffer (GL_ACTIVE_ATTRIBUTE_MAX_LENGTH, 0);
			GLsizei outLen = 0;
			GLsizei size = 0;
			GLenum type = 0;

			glGetActiveAttrib (program, index, GL_ACTIVE_ATTRIBUTE_MAX_LENGTH, &outLen, &size, &type, &buffer[0]);

			buffer.resize (outLen);

			alloc_field (result, val_id ("size"), alloc_int (size));
			alloc_field (result, val_id ("type"), alloc_int (type));
			alloc_field (result, val_id ("name"), alloc_string (buffer.c_str ()));

			return result;
		}

	}


	HL_PRIM vdynamic* HL_NAME(hl_gl_get_active_attrib) (int program, int index) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			struct AttribInfo {
				GLsizei size;
				GLenum type;
				std::string name;
			};

			AttribInfo info = OpenGLBindings::renderThread->RunCommandAndWait<AttribInfo>(__func__, [=] () {
				std::string buffer (GL_ACTIVE_ATTRIBUTE_MAX_LENGTH, 0);
				GLsizei outLen = 0;
				GLsizei size = 0;
				GLenum type = 0;

				glGetActiveAttrib (program, index, GL_ACTIVE_ATTRIBUTE_MAX_LENGTH, &outLen, &size, &type, &buffer[0]);
				buffer.resize (outLen);
				
				return AttribInfo{size, type, buffer};
			});

			char* _buffer = (char*)malloc (info.name.size() + 1);
			memcpy (_buffer, info.name.c_str(), info.name.size() + 1);

			const int id_size = hl_hash_utf8 ("size");
			const int id_type = hl_hash_utf8 ("type");
			const int id_name = hl_hash_utf8 ("name");

			vdynamic *result = (vdynamic*)hl_alloc_dynobj();
			hl_dyn_seti (result, id_size, &hlt_i32, info.size);
			hl_dyn_seti (result, id_type, &hlt_i32, info.type);
			hl_dyn_setp (result, id_name, &hlt_bytes, _buffer);

			return result;

		} else {
			char buffer[GL_ACTIVE_ATTRIBUTE_MAX_LENGTH];
			GLsizei outLen = 0;
			GLsizei size = 0;
			GLenum type = 0;

			glGetActiveAttrib (program, index, GL_ACTIVE_ATTRIBUTE_MAX_LENGTH, &outLen, &size, &type, &buffer[0]);

			char* _buffer = (char*)malloc (outLen + 1);
			memcpy (_buffer, &buffer, outLen);
			_buffer[outLen] = '\0';

			const int id_size = hl_hash_utf8 ("size");
			const int id_type = hl_hash_utf8 ("type");
			const int id_name = hl_hash_utf8 ("name");

			vdynamic *result = (vdynamic*)hl_alloc_dynobj();
			hl_dyn_seti (result, id_size, &hlt_i32, size);
			hl_dyn_seti (result, id_type, &hlt_i32, type);
			hl_dyn_setp (result, id_name, &hlt_bytes, _buffer);

			return result;
		}

	}


	value lime_gl_get_active_uniform (int program, int index) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			struct UniformInfo {
				GLsizei size;
				GLenum type;
				std::string name;
			};

			UniformInfo info = OpenGLBindings::renderThread->RunCommandAndWait<UniformInfo>(__func__, [=] () {
				std::string buffer (GL_ACTIVE_UNIFORM_MAX_LENGTH, 0);
				GLsizei outLen = 0;
				GLsizei size = 0;
				GLenum type = 0;

				glGetActiveUniform (program, index, GL_ACTIVE_UNIFORM_MAX_LENGTH, &outLen, &size, &type, &buffer[0]);
				buffer.resize (outLen);
				
				return UniformInfo{size, type, buffer};
			});

			value result = alloc_empty_object ();
			alloc_field (result, val_id ("size"), alloc_int (info.size));
			alloc_field (result, val_id ("type"), alloc_int (info.type));
			alloc_field (result, val_id ("name"), alloc_string (info.name.c_str ()));
			return result;
		} else {
			std::string buffer (GL_ACTIVE_UNIFORM_MAX_LENGTH, 0);
			GLsizei outLen = 0;
			GLsizei size = 0;
			GLenum  type = 0;

			glGetActiveUniform (program, index, GL_ACTIVE_UNIFORM_MAX_LENGTH, &outLen, &size, &type, &buffer[0]);

			buffer.resize (outLen);

			value result = alloc_empty_object ();
			alloc_field (result, val_id ("size"), alloc_int (size));
			alloc_field (result, val_id ("type"), alloc_int (type));
			alloc_field (result, val_id ("name"), alloc_string (buffer.c_str ()));

			return result;
		}

	}


	HL_PRIM vdynamic* HL_NAME(hl_gl_get_active_uniform) (int program, int index) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			struct UniformInfo {
				GLsizei size;
				GLenum type;
				std::string name;
			};

			UniformInfo info = OpenGLBindings::renderThread->RunCommandAndWait<UniformInfo>(__func__, [=] () {
				std::string buffer (GL_ACTIVE_UNIFORM_MAX_LENGTH, 0);
				GLsizei outLen = 0;
				GLsizei size = 0;
				GLenum type = 0;

				glGetActiveUniform (program, index, GL_ACTIVE_UNIFORM_MAX_LENGTH, &outLen, &size, &type, &buffer[0]);
				buffer.resize (outLen);
				
				return UniformInfo{size, type, buffer};
			});

			char* _buffer = (char*)malloc (info.name.size() + 1);
			memcpy (_buffer, info.name.c_str(), info.name.size() + 1);

			const int id_size = hl_hash_utf8 ("size");
			const int id_type = hl_hash_utf8 ("type");
			const int id_name = hl_hash_utf8 ("name");

			vdynamic *result = (vdynamic*)hl_alloc_dynobj();
			hl_dyn_seti (result, id_size, &hlt_i32, info.size);
			hl_dyn_seti (result, id_type, &hlt_i32, info.type);
			hl_dyn_setp (result, id_name, &hlt_bytes, _buffer);

			return result;
		} else {
			char* buffer[GL_ACTIVE_UNIFORM_MAX_LENGTH];
			GLsizei outLen = 0;
			GLsizei size = 0;
			GLenum type = 0;

			glGetActiveUniform (program, index, GL_ACTIVE_UNIFORM_MAX_LENGTH, &outLen, &size, &type, (GLchar*)&buffer);

			char* _buffer = (char*)malloc (outLen + 1);
			memcpy (_buffer, &buffer, outLen);
			_buffer[outLen] = '\0';

			const int id_size = hl_hash_utf8 ("size");
			const int id_type = hl_hash_utf8 ("type");
			const int id_name = hl_hash_utf8 ("name");

			vdynamic *result = (vdynamic*)hl_alloc_dynobj();
			hl_dyn_seti (result, id_size, &hlt_i32, size);
			hl_dyn_seti (result, id_type, &hlt_i32, type);
			hl_dyn_setp (result, id_name, &hlt_bytes, _buffer);

			return result;
		}

	}


	int lime_gl_get_active_uniform_blocki (int program, int uniformBlockIndex, int pname) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int>(__func__, [=] () {
				GLint param = 0;
				glGetActiveUniformBlockiv (program, uniformBlockIndex, pname, &param);
				return (int)param;
			});
		} else {
			GLint param = 0;
			glGetActiveUniformBlockiv (program, uniformBlockIndex, pname, &param);
			return param;
		}
		#else
		return 0;
		#endif

	}


	HL_PRIM int HL_NAME(hl_gl_get_active_uniform_blocki) (int program, int uniformBlockIndex, int pname) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int>(__func__, [=] () {
				GLint param = 0;
				glGetActiveUniformBlockiv (program, uniformBlockIndex, pname, &param);
				return (int)param;
			});
		} else {
			GLint param = 0;
			glGetActiveUniformBlockiv (program, uniformBlockIndex, pname, &param);
			return param;
		}
		#else
		return 0;
		#endif

	}


	void lime_gl_get_active_uniform_blockiv (int program, int uniformBlockIndex, int pname, double params) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glGetActiveUniformBlockiv (program, uniformBlockIndex, pname, (GLint*)(uintptr_t)params);
			});
		} else {
			glGetActiveUniformBlockiv (program, uniformBlockIndex, pname, (GLint*)(uintptr_t)params);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_get_active_uniform_blockiv) (int program, int uniformBlockIndex, int pname, double params) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glGetActiveUniformBlockiv (program, uniformBlockIndex, pname, (GLint*)(uintptr_t)params);
			});
		} else {
			glGetActiveUniformBlockiv (program, uniformBlockIndex, pname, (GLint*)(uintptr_t)params);
		}
		#endif

	}


	value lime_gl_get_active_uniform_block_name (int program, int uniformBlockIndex) {
		#ifdef LIME_GLES3_API
		auto readName = [=] () {
			GLint length = 0;
			glGetActiveUniformBlockiv (program, uniformBlockIndex, GL_UNIFORM_BLOCK_NAME_LENGTH, &length);
			if (length <= 0) return std::string ();

			std::string name (length, '\0');
			glGetActiveUniformBlockName (program, uniformBlockIndex, length, nullptr, &name[0]);
			return name;
		};
		auto name = OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded
			? OpenGLBindings::renderThread->RunCommandAndWait<std::string> (__func__, readName)
			: readName ();
		return alloc_string (name.c_str ());
		#else
		return alloc_null ();
		#endif
	}


	HL_PRIM vbyte* HL_NAME(hl_gl_get_active_uniform_block_name) (int program, int uniformBlockIndex) {

		#ifdef LIME_GLES3_API
		GLint length;
		glGetActiveUniformBlockiv (program, uniformBlockIndex, GL_UNIFORM_BLOCK_NAME_LENGTH, &length);

		char* buffer = (char*)malloc (length + 1);

		glGetActiveUniformBlockName (program, uniformBlockIndex, length, 0, buffer);

		buffer[length] = '\0';
		return (vbyte*)buffer;
		#else
		return NULL;
		#endif

	}


	void lime_gl_get_active_uniformsiv (int program, value uniformIndices, int pname, double params) {

		#ifdef LIME_GLES3_API
		GLsizei size = val_array_size (uniformIndices);
		GLenum *_uniformIndices = (GLenum*)alloca (size * sizeof(GLenum));

		for (int i = 0; i < size; i++) {

			_uniformIndices[i] = val_int (val_array_i (uniformIndices, i));

		}

		glGetActiveUniformsiv (program, size, _uniformIndices, pname, (GLint*)(uintptr_t)params);
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_get_active_uniformsiv) (int program, hl_varray* uniformIndices, int pname, double params) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			GLsizei size = uniformIndices->size;
			std::unique_ptr<GLenum[]> indicesCopy (new GLenum[size]);
			GLenum *src = (GLenum*)hl_aptr (uniformIndices, int);
			for(int i=0; i<size; i++) indicesCopy[i] = src[i];

			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [&] () {
				glGetActiveUniformsiv (program, size, indicesCopy.get (), pname, (GLint*)(uintptr_t)params);
			});
		} else {
			GLsizei size = uniformIndices->size;
			glGetActiveUniformsiv (program, size, (GLenum*)hl_aptr (uniformIndices, int), pname, (GLint*)(uintptr_t)params);
		}
		#endif

	}


	value lime_gl_get_attached_shaders (int program) {

		GLsizei maxCount = 0;
		glGetProgramiv (program, GL_ATTACHED_SHADERS, &maxCount);

		if (!maxCount) {

			return alloc_null ();

		}

		GLsizei count;
		GLuint* shaders = new GLuint[maxCount];

		glGetAttachedShaders (program, maxCount, &count, shaders);

		value data = alloc_array (maxCount);

		for (int i = 0; i < maxCount; i++) {

			val_array_set_i (data, i, alloc_int (shaders[i]));

		}

		delete[] shaders;
		return data;

	}


	HL_PRIM varray* HL_NAME(hl_gl_get_attached_shaders) (int program) {

		GLsizei maxCount = 0;
		glGetProgramiv (program, GL_ATTACHED_SHADERS, &maxCount);

		if (!maxCount) {

			return NULL;

		}

		GLsizei count;
		varray* data = hl_alloc_array (&hlt_i32, maxCount);

		glGetAttachedShaders (program, maxCount, &count, (GLuint*)hl_aptr (data, int));

		return data;

	}


	int lime_gl_get_attrib_location (int program, HxString name) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::string nameStr(name.__s);
			return OpenGLBindings::renderThread->RunCommandAndWaitOr<int>(__func__, [=] () {
				return glGetAttribLocation (program, nameStr.c_str());
			}, -1);
		} else {
			return glGetAttribLocation (program, name.__s);
		}

	}


	HL_PRIM int HL_NAME(hl_gl_get_attrib_location) (int program, hl_vstring* name) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::string nameStr = name ? (char*)hl_to_utf8(name->bytes) : "";
			return OpenGLBindings::renderThread->RunCommandAndWaitOr<int>(__func__, [=] () {
				return glGetAttribLocation (program, nameStr.c_str());
			}, -1);
		} else {
			return glGetAttribLocation (program, name ? (char*)hl_to_utf8 (name->bytes) : NULL);
		}

	}


	bool lime_gl_get_boolean (int pname) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<bool>(__func__, [=] () {
				GLboolean params = 0;
				glGetBooleanv (pname, &params);
				return (bool)params;
			});
		} else {
			GLboolean params = 0;
			glGetBooleanv (pname, &params);
			return params;
		}

	}


	HL_PRIM bool HL_NAME(hl_gl_get_boolean) (int pname) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<bool>(__func__, [=] () {
				unsigned char params;
				glGetBooleanv (pname, &params);
				return params;
			});
		} else {
			unsigned char params;
			glGetBooleanv (pname, &params);
			return params;
		}

	}


	void lime_gl_get_booleanv (int pname, double params) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glGetBooleanv (pname, (GLboolean*)(uintptr_t)params);
			});
		} else {
			glGetBooleanv (pname, (GLboolean*)(uintptr_t)params);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_get_booleanv) (int pname, double params) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glGetBooleanv (pname, (GLboolean*)(uintptr_t)params);
			});
		} else {
			glGetBooleanv (pname, (GLboolean*)(uintptr_t)params);
		}

	}


	int lime_gl_get_buffer_parameteri (int target, int index) {

		auto query = [=] () {
			GLint params = 0;
			glGetBufferParameteriv (target, index, &params);
			return params;
		};
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded)
			return OpenGLBindings::renderThread->RunCommandAndWait<int>(__func__, query);
		return query();

	}


	HL_PRIM int HL_NAME(hl_gl_get_buffer_parameteri) (int target, int index) {

		return lime_gl_get_buffer_parameteri (target, index);

	}


	void lime_gl_get_buffer_parameteri64v (int target, int index, double params) {

		#ifdef LIME_GLES3_API
		auto query = [=] () {
			glGetBufferParameteri64v (target, index, (GLint64*)(uintptr_t)params);
		};
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded)
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, query);
		else
			query();
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_get_buffer_parameteri64v) (int target, int index, double params) {

		lime_gl_get_buffer_parameteri64v (target, index, params);

	}


	void lime_gl_get_buffer_parameteriv (int target, int index, double params) {

		auto query = [=] () {
			glGetBufferParameteriv (target, index, (GLint*)(uintptr_t)params);
		};
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded)
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, query);
		else
			query();

	}


	HL_PRIM void HL_NAME(hl_gl_get_buffer_parameteriv) (int target, int index, double params) {

		lime_gl_get_buffer_parameteriv (target, index, params);

	}


	double lime_gl_get_buffer_pointerv (int target, int pname) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<double>(__func__, [=] () {
				uintptr_t result = 0;
				#ifdef LIME_GLES3_API
				glGetBufferPointerv (target, pname, (void**)&result);
				#endif
				return (double)result;
			});
		} else {
			uintptr_t result = 0;
			#ifdef LIME_GLES3_API
			glGetBufferPointerv (target, pname, (void**)&result);
			#endif
			return (double)result;
		}

	}


	HL_PRIM double HL_NAME(hl_gl_get_buffer_pointerv) (int target, int pname) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<double>(__func__, [=] () {
				uintptr_t result = 0;
				#ifdef LIME_GLES3_API
				glGetBufferPointerv (target, pname, (void**)&result);
				#endif
				return (double)result;
			});
		} else {
			uintptr_t result = 0;
			#ifdef LIME_GLES3_API
			glGetBufferPointerv (target, pname, (void**)&result);
			#endif
			return (double)result;
		}

	}


	void lime_gl_get_buffer_sub_data (int target, double offset, int size, double data) {

		#ifndef LIME_GLES
		glGetBufferSubData (target, (GLintptr)(uintptr_t)offset, size, (void*)(uintptr_t)data);
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_get_buffer_sub_data) (int target, double offset, int size, double data) {

		#ifndef LIME_GLES
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glGetBufferSubData (target, (GLintptr)(uintptr_t)offset, size, (void*)(uintptr_t)data);
			});
		} else {
			glGetBufferSubData (target, (GLintptr)(uintptr_t)offset, size, (void*)(uintptr_t)data);
		}
		#endif

	}


	value lime_gl_get_context_attributes () {

		value result = alloc_empty_object ();

		alloc_field (result, val_id ("alpha"), alloc_bool (true));
		alloc_field (result, val_id ("depth"), alloc_bool (true));
		alloc_field (result, val_id ("stencil"), alloc_bool (true));
		alloc_field (result, val_id ("antialias"), alloc_bool (true));

		return result;

	}


	HL_PRIM vdynamic* HL_NAME(hl_gl_get_context_attributes) () {

		const int id_alpha = hl_hash_utf8 ("alpha");
		const int id_depth = hl_hash_utf8 ("depth");
		const int id_stencil = hl_hash_utf8 ("stencil");
		const int id_antialias = hl_hash_utf8 ("antialias");

		// TODO: Handle if depth and stencil are disabled

		vdynamic *result = (vdynamic*)hl_alloc_dynobj();
		hl_dyn_seti (result, id_alpha, &hlt_bool, true);
		hl_dyn_seti (result, id_depth, &hlt_bool, true);
		hl_dyn_seti (result, id_stencil, &hlt_bool, true);
		hl_dyn_seti (result, id_antialias, &hlt_bool, true);

		return result;

	}


	int lime_gl_get_error () {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int>(__func__, [=] () {
				return glGetError ();
			});
		} else {
			return glGetError ();
		}

	}


	HL_PRIM int HL_NAME(hl_gl_get_error) () {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int>(__func__, [=] () {
				return glGetError ();
			});
		} else {
			return glGetError ();
		}

	}


	value lime_gl_get_extension (HxString name) {

		#if (defined (HX_LINUX) || defined (HX_WINDOWS) || defined (HX_MACOS)) && !defined (NATIVE_TOOLKIT_SDL_ANGLE) && !defined (RASPBERRYPI)
		if (!glDebugMessageCallback_ptr && strcmp (name.__s, "KHR_debug") == 0) {

			glDebugMessageCallback_ptr = (GL_DebugMessageCallback_Func)SDL_GL_GetProcAddress ("glDebugMessageCallback");

			if (!glDebugMessageCallback_ptr) {

				glDebugMessageCallback_ptr = (GL_DebugMessageCallback_Func)SDL_GL_GetProcAddress ("glDebugMessageCallbackKHR");

			}

			if (glDebugMessageCallback_ptr) {

				glDebugMessageCallback_ptr ((GLDEBUGPROCARB)gl_debug_callback, NULL);

			}

		}
		#endif

		// void *result = 0;

		// #ifdef LIME_SDL
		// result = SDL_GL_GetProcAddress (name.__s);
		// #endif

		// if (result) {

		// 	static bool init = false;
		// 	static vkind functionKind;

		// 	if (!init) {

		// 		init = true;
		// 		kind_share (&functionKind, "function");

		// 	}

		// 	return alloc_abstract (functionKind, result);

		// }

		return alloc_null ();

	}


	HL_PRIM vdynamic* HL_NAME(hl_gl_get_extension) (hl_vstring* name) {

		if (name == NULL) return NULL;

		#if (defined (HX_LINUX) || defined (HX_WINDOWS) || defined (HX_MACOS)) && !defined (NATIVE_TOOLKIT_SDL_ANGLE) && !defined (RASPBERRYPI)
		if (!glDebugMessageCallback_ptr && strcmp (hl_to_utf8 (name->bytes), "KHR_debug") == 0) {

			glDebugMessageCallback_ptr = (GL_DebugMessageCallback_Func)SDL_GL_GetProcAddress ("glDebugMessageCallback");

			if (!glDebugMessageCallback_ptr) {

				glDebugMessageCallback_ptr = (GL_DebugMessageCallback_Func)SDL_GL_GetProcAddress ("glDebugMessageCallbackKHR");

			}

			if (glDebugMessageCallback_ptr) {

				glDebugMessageCallback_ptr ((GLDEBUGPROCARB)gl_debug_callback, NULL);

			}

		}
		#endif

		// void *result = 0;

		// #ifdef LIME_SDL
		// result = SDL_GL_GetProcAddress (name.__s);
		// #endif

		// if (result) {

		// 	static bool init = false;
		// 	static vkind functionKind;

		// 	if (!init) {

		// 		init = true;
		// 		kind_share (&functionKind, "function");

		// 	}

		// 	return alloc_abstract (functionKind, result);

		// }

		return NULL;

	}


	float lime_gl_get_float (int pname) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<float>(__func__, [=] () {
				GLfloat params = 0;
				glGetFloatv (pname, &params);
				return (float)params;
			});
		} else {
			GLfloat params = 0;
			glGetFloatv (pname, &params);
			return params;
		}

	}


	HL_PRIM float HL_NAME(hl_gl_get_float) (int pname) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<float>(__func__, [=] () {
				GLfloat params = 0;
				glGetFloatv (pname, &params);
				return (float)params;
			});
		} else {
			GLfloat params;
			glGetFloatv (pname, &params);
			return params;
		}

	}


	void lime_gl_get_floatv (int pname, double params) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glGetFloatv (pname, (GLfloat*)(uintptr_t)params);
			});
		} else {
			glGetFloatv (pname, (GLfloat*)(uintptr_t)params);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_get_floatv) (int pname, double params) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glGetFloatv (pname, (GLfloat*)(uintptr_t)params);
			});
		} else {
			glGetFloatv (pname, (GLfloat*)(uintptr_t)params);
		}

	}


	int lime_gl_get_frag_data_location (int program, HxString name) {

		#ifdef LIME_GLES3_API
		return glGetFragDataLocation (program, name.__s);
		#else
		return 0;
		#endif

	}


	HL_PRIM int HL_NAME(hl_gl_get_frag_data_location) (int program, hl_vstring* name) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::string nameStr = name ? (char*)hl_to_utf8(name->bytes) : "";
			return OpenGLBindings::renderThread->RunCommandAndWait<int>(__func__, [=] () {
				return glGetFragDataLocation (program, nameStr.c_str());
			});
		} else {
			return glGetFragDataLocation (program, name ? (char*)hl_to_utf8 (name->bytes) : NULL);
		}
		#else
		return 0;
		#endif

	}


	int lime_gl_get_framebuffer_attachment_parameteri (int target, int attachment, int pname) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int>(__func__, [=] () {
				GLint params = 0;
				glGetFramebufferAttachmentParameteriv (target, attachment, pname, &params);
				return params;
			});
		} else {
			GLint params = 0;
			glGetFramebufferAttachmentParameteriv (target, attachment, pname, &params);
			return params;
		}

	}


	HL_PRIM int HL_NAME(hl_gl_get_framebuffer_attachment_parameteri) (int target, int attachment, int pname) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int>(__func__, [=] () {
				GLint params = 0;
				glGetFramebufferAttachmentParameteriv (target, attachment, pname, &params);
				return params;
			});
		} else {
			GLint params = 0;
			glGetFramebufferAttachmentParameteriv (target, attachment, pname, &params);
			return params;
		}

	}


	void lime_gl_get_framebuffer_attachment_parameteriv (int target, int attachment, int pname, double params) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glGetFramebufferAttachmentParameteriv (target, attachment, pname, (GLint*)(uintptr_t)params);
			});
		} else {
			glGetFramebufferAttachmentParameteriv (target, attachment, pname, (GLint*)(uintptr_t)params);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_get_framebuffer_attachment_parameteriv) (int target, int attachment, int pname, double params) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glGetFramebufferAttachmentParameteriv (target, attachment, pname, (GLint*)(uintptr_t)params);
			});
		} else {
			glGetFramebufferAttachmentParameteriv (target, attachment, pname, (GLint*)(uintptr_t)params);
		}

	}


	int lime_gl_get_integer (int pname) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int>(__func__, [=] () {
				GLint params = 0;
				glGetIntegerv (pname, &params);
				return (int)params;
			});
		} else {
			GLint params = 0;
			glGetIntegerv (pname, &params);
			return params;
		}

	}


	HL_PRIM int HL_NAME(hl_gl_get_integer) (int pname) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int>(__func__, [=] () {
				GLint params = 0;
				glGetIntegerv (pname, &params);
				return (int)params;
			});
		} else {
			GLint params;
			glGetIntegerv (pname, &params);
			return params;
		}

	}


	void lime_gl_get_integer64v (int pname, double params) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glGetInteger64v (pname, (GLint64*)(uintptr_t)params);
			});
		} else {
			glGetInteger64v (pname, (GLint64*)(uintptr_t)params);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_get_integer64v) (int pname, double params) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glGetInteger64v (pname, (GLint64*)(uintptr_t)params);
			});
		} else {
			glGetInteger64v (pname, (GLint64*)(uintptr_t)params);
		}
		#endif

	}


	void lime_gl_get_integer64i_v (int pname, int index, double params) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glGetInteger64i_v (pname, index, (GLint64*)(uintptr_t)params);
			});
		} else {
			glGetInteger64i_v (pname, index, (GLint64*)(uintptr_t)params);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_get_integer64i_v) (int pname, int index, double params) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glGetInteger64i_v (pname, index, (GLint64*)(uintptr_t)params);
			});
		} else {
			glGetInteger64i_v (pname, index, (GLint64*)(uintptr_t)params);
		}
		#endif

	}


	void lime_gl_get_integerv (int pname, double params) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glGetIntegerv (pname, (GLint*)(uintptr_t)params);
			});
		} else {
			glGetIntegerv (pname, (GLint*)(uintptr_t)params);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_get_integerv) (int pname, double params) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glGetIntegerv (pname, (GLint*)(uintptr_t)params);
			});
		} else {
			glGetIntegerv (pname, (GLint*)(uintptr_t)params);
		}

	}


	void lime_gl_get_integeri_v (int pname, int index, double params) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glGetIntegeri_v (pname, index, (GLint*)(uintptr_t)params);
			});
		} else {
			glGetIntegeri_v (pname, index, (GLint*)(uintptr_t)params);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_get_integeri_v) (int pname, int index, double params) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glGetIntegeri_v (pname, index, (GLint*)(uintptr_t)params);
			});
		} else {
			glGetIntegeri_v (pname, index, (GLint*)(uintptr_t)params);
		}
		#endif

	}


	void lime_gl_get_internalformativ (int target, int internalformat, int pname, int bufSize, double params) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glGetInternalformativ (target, internalformat, pname, (GLsizei)bufSize, (GLint*)(uintptr_t)params);
			});
		} else {
			glGetInternalformativ (target, internalformat, pname, (GLsizei)bufSize, (GLint*)(uintptr_t)params);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_get_internalformativ) (int target, int internalformat, int pname, int bufSize, double params) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glGetInternalformativ (target, internalformat, pname, (GLsizei)bufSize, (GLint*)(uintptr_t)params);
			});
		} else {
			glGetInternalformativ (target, internalformat, pname, (GLsizei)bufSize, (GLint*)(uintptr_t)params);
		}
		#endif

	}


	void lime_gl_get_program_binary (int program, int binaryFormat, value bytes) {

		#ifdef LIME_GLES3_API
		GLint size = 0;
		glGetProgramiv (program, GL_PROGRAM_BINARY_LENGTH, &size);

		if (size > 0) {

			Bytes _bytes (bytes);
			_bytes.Resize (size);

			glGetProgramBinary (program, size, &size, (GLenum*)&binaryFormat, _bytes.b);

		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_get_program_binary) (int program, int binaryFormat, Bytes* bytes) {

		#ifdef LIME_GLES3_API
		GLint size = 0;
		glGetProgramiv (program, GL_PROGRAM_BINARY_LENGTH, &size);

		if (size > 0) {

			bytes->Resize (size);

			glGetProgramBinary (program, size, &size, (GLenum*)&binaryFormat, bytes->b);

		}
		#endif

	}


	value lime_gl_get_program_info_log (int handle) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::string log = OpenGLBindings::renderThread->RunCommandAndWait<std::string>(__func__, [=] () {
				GLuint program = handle;
				GLint logSize = 0;
				glGetProgramiv (program, GL_INFO_LOG_LENGTH, &logSize);

				if (logSize == 0) {
					return std::string("");
				}

				std::string buffer (logSize, 0);
				glGetProgramInfoLog (program, logSize, 0, &buffer[0]);
				return buffer;
			});

			if (log.empty()) {
				return alloc_null ();
			}
			return alloc_string (log.c_str ());

		} else {
			GLuint program = handle;

			GLint logSize = 0;
			glGetProgramiv (program, GL_INFO_LOG_LENGTH, &logSize);

			if (logSize == 0) {
				return alloc_null ();
			}

			std::string buffer (logSize, 0);
			glGetProgramInfoLog (program, logSize, 0, &buffer[0]);
			return alloc_string (buffer.c_str ());
		}

	}


	HL_PRIM vbyte* HL_NAME(hl_gl_get_program_info_log) (int handle) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::string log = OpenGLBindings::renderThread->RunCommandAndWait<std::string>(__func__, [=] () {
				GLuint program = handle;
				GLint logSize = 0;
				glGetProgramiv (program, GL_INFO_LOG_LENGTH, &logSize);
				if (logSize == 0) return std::string("");
				std::string buffer(logSize, 0);
				glGetProgramInfoLog (program, logSize, 0, &buffer[0]);
				return buffer;
			});

			if (log.empty()) return NULL;
			
			char* buffer = (char*)malloc(log.size() + 1);
			memcpy(buffer, log.c_str(), log.size() + 1);
			return (vbyte*)buffer;
		} else {
			GLuint program = handle;

			GLint logSize = 0;
			glGetProgramiv (program, GL_INFO_LOG_LENGTH, &logSize);

			if (logSize == 0) {

				return NULL;

			}

			char* buffer = (char*)malloc (logSize + 1);

			glGetProgramInfoLog (program, logSize, 0, buffer);

			buffer[logSize] = '\0';
			return (vbyte*)buffer;
		}

	}


	int lime_gl_get_programi (int program, int pname) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int>(__func__, [=] () {
				GLint params = 0;
				glGetProgramiv (program, pname, &params);
				return params;
			});
		} else {
			GLint params = 0;
			glGetProgramiv (program, pname, &params);
			return params;
		}

	}


	HL_PRIM int HL_NAME(hl_gl_get_programi) (int program, int pname) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int>(__func__, [=] () {
				GLint params = 0;
				glGetProgramiv (program, pname, &params);
				return (int)params;
			});
		} else {
			GLint params = 0;
			glGetProgramiv (program, pname, &params);
			return params;
		}

	}


	void lime_gl_get_programiv (int program, int pname, double params) {

		glGetProgramiv (program, pname, (GLint*)(uintptr_t)params);

	}


	HL_PRIM void HL_NAME(hl_gl_get_programiv) (int program, int pname, double params) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glGetProgramiv (program, pname, (GLint*)(uintptr_t)params);
			});
		} else {
			glGetProgramiv (program, pname, (GLint*)(uintptr_t)params);
		}

	}


	int lime_gl_get_queryi (int target, int pname) {

		GLint param = 0;
		#ifdef LIME_GLES3_API
		glGetQueryiv (target, pname, &param);
		#endif
		return param;

	}


	HL_PRIM int HL_NAME(hl_gl_get_queryi) (int target, int pname) {

		GLint param = 0;
		#ifdef LIME_GLES3_API
		glGetQueryiv (target, pname, &param);
		#endif
		return param;

	}


	void lime_gl_get_queryiv (int target, int pname, double params) {

		#ifdef LIME_GLES3_API
		glGetQueryiv (target, pname, (GLint*)(uintptr_t)params);
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_get_queryiv) (int target, int pname, double params) {

		#ifdef LIME_GLES3_API
		glGetQueryiv (target, pname, (GLint*)(uintptr_t)params);
		#endif

	}


	int lime_gl_get_query_objectui (int query, int pname) {

		GLuint param = 0;
		#ifdef LIME_GLES3_API
		glGetQueryObjectuiv (query, pname, &param);
		#endif
		return param;

	}


	HL_PRIM int HL_NAME(hl_gl_get_query_objectui) (int query, int pname) {

		GLuint param = 0;
		#ifdef LIME_GLES3_API
		glGetQueryObjectuiv (query, pname, &param);
		#endif
		return param;

	}


	void lime_gl_get_query_objectuiv (int query, int pname, double params) {

		#ifdef LIME_GLES3_API
		glGetQueryObjectuiv (query, pname, (GLuint*)(uintptr_t)params);
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_get_query_objectuiv) (int query, int pname, double params) {

		#ifdef LIME_GLES3_API
		glGetQueryObjectuiv (query, pname, (GLuint*)(uintptr_t)params);
		#endif

	}


	int lime_gl_get_renderbuffer_parameteri (int target, int pname) {

		GLint param = 0;
		glGetRenderbufferParameteriv (target, pname, &param);
		return param;

	}


	HL_PRIM int HL_NAME(hl_gl_get_renderbuffer_parameteri) (int target, int pname) {

		GLint param = 0;
		glGetRenderbufferParameteriv (target, pname, &param);
		return param;

	}


	void lime_gl_get_renderbuffer_parameteriv (int target, int pname, double params) {

		glGetRenderbufferParameteriv (target, pname, (GLint*)(uintptr_t)params);

	}


	HL_PRIM void HL_NAME(hl_gl_get_renderbuffer_parameteriv) (int target, int pname, double params) {

		glGetRenderbufferParameteriv (target, pname, (GLint*)(uintptr_t)params);

	}


	float lime_gl_get_sampler_parameterf (int sampler, int pname) {

		GLfloat param = 0;
		#ifdef LIME_GLES3_API
		glGetSamplerParameterfv (sampler, pname, &param);
		#endif
		return param;

	}


	HL_PRIM float HL_NAME(hl_gl_get_sampler_parameterf) (int sampler, int pname) {

		GLfloat param = 0;
		#ifdef LIME_GLES3_API
		glGetSamplerParameterfv (sampler, pname, &param);
		#endif
		return param;

	}


	void lime_gl_get_sampler_parameterfv (int sampler, int pname, double params) {

		#ifdef LIME_GLES3_API
		glGetSamplerParameterfv (sampler, pname, (GLfloat*)(uintptr_t)params);
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_get_sampler_parameterfv) (int sampler, int pname, double params) {

		#ifdef LIME_GLES3_API
		glGetSamplerParameterfv (sampler, pname, (GLfloat*)(uintptr_t)params);
		#endif

	}


	int lime_gl_get_sampler_parameteri (int sampler, int pname) {

		GLint param = 0;
		#ifdef LIME_GLES3_API
		glGetSamplerParameteriv (sampler, pname, &param);
		#endif
		return param;

	}


	HL_PRIM int HL_NAME(hl_gl_get_sampler_parameteri) (int sampler, int pname) {

		GLint param = 0;
		#ifdef LIME_GLES3_API
		glGetSamplerParameteriv (sampler, pname, &param);
		#endif
		return param;

	}


	void lime_gl_get_sampler_parameteriv (int sampler, int pname, double params) {

		#ifdef LIME_GLES3_API
		glGetSamplerParameteriv (sampler, pname, (GLint*)(uintptr_t)params);
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_get_sampler_parameteriv) (int sampler, int pname, double params) {

		#ifdef LIME_GLES3_API
		glGetSamplerParameteriv (sampler, pname, (GLint*)(uintptr_t)params);
		#endif

	}


	value lime_gl_get_shader_info_log (int handle) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::string log = OpenGLBindings::renderThread->RunCommandAndWait<std::string>(__func__, [=] () {
				GLuint shader = handle;
				GLint logSize = 0;
				glGetShaderiv (shader, GL_INFO_LOG_LENGTH, &logSize);

				if (logSize == 0) {
					return std::string("");
				}

				std::string buffer (logSize, 0);
				GLint writeSize;
				glGetShaderInfoLog (shader, logSize, &writeSize, &buffer[0]);
				return buffer;
			});

			if (log.empty()) {
				return alloc_null ();
			}
			return alloc_string (log.c_str ());

		} else {
			GLuint shader = handle;
			GLint logSize = 0;
			glGetShaderiv (shader, GL_INFO_LOG_LENGTH, &logSize);

			if (logSize == 0) {
				return alloc_null ();
			}

			std::string buffer (logSize, 0);
			GLint writeSize;
			glGetShaderInfoLog (shader, logSize, &writeSize, &buffer[0]);
			return alloc_string (buffer.c_str ());
		}

	}


	HL_PRIM vbyte* HL_NAME(hl_gl_get_shader_info_log) (int handle) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::string log = OpenGLBindings::renderThread->RunCommandAndWait<std::string>(__func__, [=] () {
				GLuint shader = handle;
				GLint logSize = 0;
				glGetShaderiv (shader, GL_INFO_LOG_LENGTH, &logSize);
				if (logSize == 0) return std::string("");
				std::string buffer(logSize, 0);
				GLint writeSize;
				glGetShaderInfoLog (shader, logSize, &writeSize, &buffer[0]);
				return buffer;
			});

			if (log.empty()) return NULL;
			
			char* buffer = (char*)malloc(log.size() + 1);
			memcpy(buffer, log.c_str(), log.size() + 1);
			return (vbyte*)buffer;
		} else {
			GLuint shader = handle;

			GLint logSize = 0;
			glGetShaderiv (shader, GL_INFO_LOG_LENGTH, &logSize);

			if (logSize == 0) {

				return NULL;

			}

			char* buffer = (char*)malloc (logSize + 1);
			GLint writeSize;
			glGetShaderInfoLog (shader, logSize, &writeSize, buffer);

			buffer[logSize] = '\0';
			return (vbyte*)buffer;
		}

	}


	int lime_gl_get_shaderi (int shader, int pname) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int>(__func__, [=] () {
				GLint params = 0;
				glGetShaderiv (shader, pname, &params);
				return params;
			});
		} else {
			GLint params = 0;
			glGetShaderiv (shader, pname, &params);
			return params;
		}

	}


	HL_PRIM int HL_NAME(hl_gl_get_shaderi) (int shader, int pname) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int>(__func__, [=] () {
				GLint params = 0;
				glGetShaderiv (shader, pname, &params);
				return (int)params;
			});
		} else {
			GLint params = 0;
			glGetShaderiv (shader, pname, &params);
			return params;
		}

	}


	void lime_gl_get_shaderiv (int shader, int pname, double params) {

		glGetShaderiv (shader, pname, (GLint*)(uintptr_t)params);

	}


	HL_PRIM void HL_NAME(hl_gl_get_shaderiv) (int shader, int pname, double params) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glGetShaderiv (shader, pname, (GLint*)(uintptr_t)params);
			});
		} else {
			glGetShaderiv (shader, pname, (GLint*)(uintptr_t)params);
		}

	}


	value lime_gl_get_shader_precision_format (int shadertype, int precisiontype) {

		#ifdef LIME_GLES

		GLint range[2];
		GLint precision;

		glGetShaderPrecisionFormat (shadertype, precisiontype, range, &precision);

		value result = alloc_empty_object ();
		alloc_field (result, val_id ("rangeMin"), alloc_int (range[0]));
		alloc_field (result, val_id ("rangeMax"), alloc_int (range[1]));
		alloc_field (result, val_id ("precision"), alloc_int (precision));
		return result;

		#else

		return alloc_null ();

		#endif

	}


	HL_PRIM vdynamic* HL_NAME(hl_gl_get_shader_precision_format) (int shadertype, int precisiontype) {

		#ifdef LIME_GLES

		GLint range[2];
		GLint precision;

		glGetShaderPrecisionFormat (shadertype, precisiontype, range, &precision);

		const int id_rangeMin = hl_hash_utf8 ("rangeMin");
		const int id_rangeMax = hl_hash_utf8 ("rangeMax");
		const int id_precision = hl_hash_utf8 ("precision");

		vdynamic *result = (vdynamic*)hl_alloc_dynobj();
		hl_dyn_seti (result, id_rangeMin, &hlt_i32, range[0]);
		hl_dyn_seti (result, id_rangeMax, &hlt_i32, range[1]);
		hl_dyn_seti (result, id_precision, &hlt_i32, precision);
		return result;

		#else

		return NULL;

		#endif

	}


	value lime_gl_get_shader_source (int shader) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::string source = OpenGLBindings::renderThread->RunCommandAndWait<std::string>(__func__, [=] () {
				GLint len = 0;
				glGetShaderiv (shader, GL_SHADER_SOURCE_LENGTH, &len);

				if (len == 0) {
					return std::string("");
				}

				char *buf = new char[len + 1];
				glGetShaderSource (shader, len + 1, 0, buf);
				std::string s(buf);
				delete [] buf;
				return s;
			});

			if (source.empty()) {
				return alloc_null ();
			}
			return alloc_string (source.c_str());
		} else {
			GLint len = 0;
			glGetShaderiv (shader, GL_SHADER_SOURCE_LENGTH, &len);

			if (len == 0) {
				return alloc_null ();
			}

			char *buf = new char[len + 1];
			glGetShaderSource (shader, len + 1, 0, buf);
			value result = alloc_string (buf);

			delete [] buf;

			return result;
		}

	}


	HL_PRIM vbyte* HL_NAME(hl_gl_get_shader_source) (int shader) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::string source = OpenGLBindings::renderThread->RunCommandAndWait<std::string>(__func__, [=] () {
				GLint len = 0;
				glGetShaderiv (shader, GL_SHADER_SOURCE_LENGTH, &len);
				if (len == 0) return std::string("");
				std::string buffer(len, 0);
				glGetShaderSource (shader, len, 0, &buffer[0]);
				return buffer;
			});

			if (source.empty()) return NULL;

			char *result = new char[source.size() + 1];
			memcpy(result, source.c_str(), source.size() + 1);
			return (vbyte*)result;
		} else {
			GLint len = 0;
			glGetShaderiv (shader, GL_SHADER_SOURCE_LENGTH, &len);

			if (len == 0) {

				return NULL;

			}

			char *result = new char[len + 1];
			glGetShaderSource (shader, len, 0, result);

			result[len] = '\0';
			return (vbyte*)result;
		}

	}


	value lime_gl_get_string (int pname) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::string val = OpenGLBindings::renderThread->RunCommandAndWait<std::string>(__func__, [=] () {
				const char* result = (const char*)glGetString (pname);
				return result ? std::string(result) : std::string("");
			});

			if (val.empty()) {
				return alloc_null ();
			} else {
				return alloc_string (val.c_str());
			}
		} else {
			const char* val = (const char*)glGetString (pname);
			if (val) {
				return alloc_string (val);
			} else {
				return alloc_null ();
			}
		}

	}


	HL_PRIM vbyte* HL_NAME(hl_gl_get_string) (int pname) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::string val = OpenGLBindings::renderThread->RunCommandAndWait<std::string>(__func__, [=] () {
				const char* result = (const char*)glGetString (pname);
				return result ? std::string(result) : std::string("");
			});

			if (val.empty()) return NULL;
			
			char* buffer = (char*)malloc(val.size() + 1);
			memcpy(buffer, val.c_str(), val.size() + 1);
			return (vbyte*)buffer;
		} else {
			const char* val = (const char*)glGetString (pname);

			if (val) {

				int size = strlen (val);
				char* result = (char*)malloc (size + 1);
				memcpy (result, val, size);
				result[size] = '\0';
				return (vbyte*)result;

			} else {

				return NULL;

			}
		}

	}


	value lime_gl_get_stringi (int pname, int index) {

		#ifdef LIME_GLES3_API
		const char* val = (const char*)glGetStringi (pname, index);

		if (val) {

			return alloc_string (val);

		} else {

			return alloc_null ();

		}
		#else
		return alloc_null ();
		#endif

	}


	HL_PRIM vbyte* HL_NAME(hl_gl_get_stringi) (int pname, int index) {

		#ifdef LIME_GLES3_API
		const char* val = (const char*)glGetStringi (pname, index);

		if (val) {

			int size = strlen (val);
			char* result = (char*)malloc (size + 1);
			memcpy (result, val, size);
			result[size] = '\0';
			return (vbyte*)result;

		} else {

			return NULL;

		}
		#else
		return NULL;
		#endif

	}


	int lime_gl_get_sync_parameteri (value sync, int pname) {

		// TODO

		GLint param = 0;
		//glGetSynciv ((GLsync)(uintptr_t)sync, pname, &param);
		return param;

	}


	HL_PRIM int HL_NAME(hl_gl_get_sync_parameteri) (HL_CFFIPointer* sync, int pname) {

		// TODO

		GLint param = 0;
		//glGetSynciv ((GLsync)(uintptr_t)sync, pname, &param);
		return param;

	}


	void lime_gl_get_sync_parameteriv (value sync, int pname, double params) {

		// TODO

		//glGetSynciv ((GLsync)(uintptr_t)sync, pname, (GLint*)(uintptr_t)param);

	}


	HL_PRIM void HL_NAME(hl_gl_get_sync_parameteriv) (HL_CFFIPointer* sync, int pname, double params) {

		// TODO

		//glGetSynciv ((GLsync)(uintptr_t)sync, pname, (GLint*)(uintptr_t)param);

	}


	float lime_gl_get_tex_parameterf (int target, int pname) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<float>(__func__, [=] () {
				GLfloat params = 0;
				glGetTexParameterfv (target, pname, &params);
				return (float)params;
			});
		} else {
			GLfloat params = 0;
			glGetTexParameterfv (target, pname, &params);
			return params;
		}

	}


	HL_PRIM float HL_NAME(hl_gl_get_tex_parameterf) (int target, int pname) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<float>(__func__, [=] () {
				GLfloat params = 0;
				glGetTexParameterfv (target, pname, &params);
				return (float)params;
			});
		} else {
			GLfloat params = 0;
			glGetTexParameterfv (target, pname, &params);
			return params;
		}

	}


	void lime_gl_get_tex_parameterfv (int target, int pname, double params) {

		glGetTexParameterfv (target, pname, (GLfloat*)(uintptr_t)params);

	}


	HL_PRIM void HL_NAME(hl_gl_get_tex_parameterfv) (int target, int pname, double params) {

		glGetTexParameterfv (target, pname, (GLfloat*)(uintptr_t)params);

	}


	int lime_gl_get_tex_level_parameteri(int target, int level, int pname) {
#if defined(LIME_SDL)
		auto query = [=]() {
#if defined(LIME_GLES) || defined(NATIVE_TOOLKIT_SDL_ANGLE)
			const char* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
			int major = 0;
			int minor = 0;
			if (!version || std::sscanf(version, "OpenGL ES %d.%d", &major, &minor) != 2 ||
				major < 3 || (major == 3 && minor == 0)) return 0;
#endif
#if defined(HX_WINDOWS)
			using Procedure = void (APIENTRY*)(GLenum, GLint, GLenum, GLint*);
#else
			using Procedure = void (*)(GLenum, GLint, GLenum, GLint*);
#endif
			const auto getLevel = reinterpret_cast<Procedure>(SDL_GL_GetProcAddress("glGetTexLevelParameteriv"));
			if (!getLevel) return 0;
			GLint result = 0;
			getLevel(target, level, pname, &result);
			return static_cast<int>(result);
		};

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded)
			return OpenGLBindings::renderThread->RunCommandAndWait<int>(__func__, query);
		return query();
#else
		return 0;
#endif
	}


	int lime_gl_get_tex_parameteri (int target, int pname) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int>(__func__, [=] () {
				GLint params = 0;
				glGetTexParameteriv (target, pname, &params);
				return (int)params;
			});
		} else {
			GLint params = 0;
			glGetTexParameteriv (target, pname, &params);
			return params;
		}

	}


	HL_PRIM int HL_NAME(hl_gl_get_tex_parameteri) (int target, int pname) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<int>(__func__, [=] () {
				GLint params = 0;
				glGetTexParameteriv (target, pname, &params);
				return (int)params;
			});
		} else {
			GLint params = 0;
			glGetTexParameteriv (target, pname, &params);
			return params;
		}

	}


	void lime_gl_get_tex_parameteriv (int target, int pname, double params) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glGetTexParameteriv (target, pname, (GLint*)(uintptr_t)params);
			});
		} else {
			glGetTexParameteriv (target, pname, (GLint*)(uintptr_t)params);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_get_tex_parameteriv) (int target, int pname, double params) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glGetTexParameteriv (target, pname, (GLint*)(uintptr_t)params);
			});
		} else {
			glGetTexParameteriv (target, pname, (GLint*)(uintptr_t)params);
		}

	}


	value lime_gl_get_transform_feedback_varying (int program, int index) {

		#ifdef LIME_GLES3_API
		value result = alloc_empty_object ();

		GLint maxLength = 0;
		glGetProgramiv (program, GL_TRANSFORM_FEEDBACK_VARYING_MAX_LENGTH, &maxLength);

		GLsizei outLen = 0;
		GLsizei size = 0;
		GLenum type = 0;

		std::string buffer (maxLength, 0);

		glGetTransformFeedbackVarying (program, index, maxLength, &outLen, &size, &type, &buffer[0]);

		buffer.resize (outLen);

		alloc_field (result, val_id ("size"), alloc_int (size));
		alloc_field (result, val_id ("type"), alloc_int (type));
		alloc_field (result, val_id ("name"), alloc_string (buffer.c_str ()));

		return result;
		#else
		return alloc_null ();
		#endif

	}


	HL_PRIM vdynamic* HL_NAME(hl_gl_get_transform_feedback_varying) (int program, int index) {

		#ifdef LIME_GLES3_API
		GLint maxLength = 0;
		glGetProgramiv (program, GL_TRANSFORM_FEEDBACK_VARYING_MAX_LENGTH, &maxLength);

		GLsizei outLen = 0;
		GLsizei size = 0;
		GLenum type = 0;

		char* buffer = (char*)malloc (maxLength);

		glGetTransformFeedbackVarying (program, index, maxLength, &outLen, &size, &type, buffer);

		char* _buffer = (char*)malloc (outLen + 1);
		memcpy (_buffer, &buffer, outLen);
		_buffer[outLen] = '\0';

		const int id_size = hl_hash_utf8 ("size");
		const int id_type = hl_hash_utf8 ("type");
		const int id_name = hl_hash_utf8 ("name");

		vdynamic *result = (vdynamic*)hl_alloc_dynobj();
		hl_dyn_seti (result, id_size, &hlt_i32, size);
		hl_dyn_seti (result, id_type, &hlt_i32, type);
		hl_dyn_setp (result, id_name, &hlt_bytes, _buffer);

		return result;
		#else
		return NULL;
		#endif

	}


	float lime_gl_get_uniformf (int program, int location) {

		GLfloat params = 0;
		glGetUniformfv (program, location, &params);
		return params;

	}


	HL_PRIM float HL_NAME(hl_gl_get_uniformf) (int program, int location) {

		GLfloat params = 0;
		glGetUniformfv (program, location, &params);
		return params;

	}


	void lime_gl_get_uniformfv (int program, int location, double params) {

		glGetUniformfv (program, location, (GLfloat*)(uintptr_t)params);

	}


	HL_PRIM void HL_NAME(hl_gl_get_uniformfv) (int program, int location, double params) {

		glGetUniformfv (program, location, (GLfloat*)(uintptr_t)params);

	}


	int lime_gl_get_uniformi (int program, int location) {

		GLint params = 0;
		glGetUniformiv (program, location, &params);
		return params;

	}


	HL_PRIM int HL_NAME(hl_gl_get_uniformi) (int program, int location) {

		GLint params = 0;
		glGetUniformiv (program, location, &params);
		return params;

	}


	void lime_gl_get_uniformiv (int program, int location, double params) {

		glGetUniformiv (program, location, (GLint*)(uintptr_t)params);

	}


	HL_PRIM void HL_NAME(hl_gl_get_uniformiv) (int program, int location, double params) {

		glGetUniformiv (program, location, (GLint*)(uintptr_t)params);

	}


	int lime_gl_get_uniformui (int program, int location) {

		GLuint params = 0;
		#ifdef LIME_GLES3_API
		glGetUniformuiv (program, location, &params);
		#endif
		return params;

	}


	HL_PRIM int HL_NAME(hl_gl_get_uniformui) (int program, int location) {

		GLuint params = 0;
		#ifdef LIME_GLES3_API
		glGetUniformuiv (program, location, &params);
		#endif
		return params;

	}


	void lime_gl_get_uniformuiv (int program, int location, double params) {

		#ifdef LIME_GLES3_API
		glGetUniformuiv (program, location, (GLuint*)(uintptr_t)params);
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_get_uniformuiv) (int program, int location, double params) {

		#ifdef LIME_GLES3_API
		glGetUniformuiv (program, location, (GLuint*)(uintptr_t)params);
		#endif

	}


	int lime_gl_get_uniform_block_index (int program, HxString uniformBlockName) {

		#ifdef LIME_GLES3_API
		return glGetUniformBlockIndex (program, uniformBlockName.__s);
		#else
		return 0;
		#endif

	}


	HL_PRIM int HL_NAME(hl_gl_get_uniform_block_index) (int program, hl_vstring* uniformBlockName) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::string nameStr = uniformBlockName ? (char*)hl_to_utf8(uniformBlockName->bytes) : "";
			return OpenGLBindings::renderThread->RunCommandAndWait<int>(__func__, [=] () {
				return glGetUniformBlockIndex (program, nameStr.c_str());
			});
		} else {
			return glGetUniformBlockIndex (program, uniformBlockName ? (char*)hl_to_utf8 (uniformBlockName->bytes) : NULL);
		}
		#else
		return 0;
		#endif

	}


	value lime_gl_get_shader_binding_locations (int program, value names, int uniformCount) {

		if (!val_is_array (names)) return alloc_null ();
		const int count = val_array_size (names);
		if (uniformCount < 0 || uniformCount > count) return alloc_null ();

		std::vector<std::string> bindingNames;
		bindingNames.reserve (count);
		for (int index = 0; index < count; ++index) {
			value name = val_array_i (names, index);
			if (!val_is_string (name)) return alloc_null ();
			bindingNames.emplace_back (val_string (name));
		}

		struct QueryResult {
			bool completed = false;
			std::vector<GLint> locations;
		};

		const auto query = [program, uniformCount, &bindingNames] () {
			QueryResult result;
			result.completed = true;
			if (!glIsProgram (program)) return result;
			GLint linked = GL_FALSE;
			glGetProgramiv (program, GL_LINK_STATUS, &linked);
			if (linked != GL_TRUE) return result;

			result.locations.reserve (bindingNames.size ());
			for (size_t index = 0; index < bindingNames.size (); ++index) {
				const char* name = bindingNames[index].c_str ();
				result.locations.push_back (index < static_cast<size_t> (uniformCount)
					? glGetUniformLocation (program, name) : glGetAttribLocation (program, name));
			}
			return result;
		};

		const QueryResult result = OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded
			? OpenGLBindings::renderThread->RunCommandAndWaitOr<QueryResult> (__func__, query, QueryResult ())
			: query ();
		if (!result.completed) return alloc_null ();

		const int size = static_cast<int> (result.locations.size ());
		value locations = alloc_array (size);
		for (int index = 0; index < size; ++index) {
			val_array_set_i (locations, index, alloc_int (result.locations[index]));
		}
		return locations;
	}


	int lime_gl_get_uniform_location (int program, HxString name) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::string nameStr(name.__s);
			return OpenGLBindings::renderThread->RunCommandAndWaitOr<int>(__func__, [=] () {
				return glGetUniformLocation (program, nameStr.c_str());
			}, -1);
		} else {
			return glGetUniformLocation (program, name.__s);
		}

	}


	HL_PRIM int HL_NAME(hl_gl_get_uniform_location) (int program, hl_vstring* name) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::string nameStr = name ? (char*)hl_to_utf8(name->bytes) : "";
			return OpenGLBindings::renderThread->RunCommandAndWaitOr<int>(__func__, [=] () {
				return glGetUniformLocation (program, nameStr.c_str());
			}, -1);
		} else {
			return glGetUniformLocation (program, name ? (char*)hl_to_utf8 (name->bytes) : NULL);
		}

	}


	float lime_gl_get_vertex_attribf (int index, int pname) {

		GLfloat params = 0;
		glGetVertexAttribfv (index, pname, &params);
		return params;

	}


	HL_PRIM float HL_NAME(hl_gl_get_vertex_attribf) (int index, int pname) {

		GLfloat params = 0;
		glGetVertexAttribfv (index, pname, &params);
		return params;

	}


	void lime_gl_get_vertex_attribfv (int index, int pname, double params) {

		glGetVertexAttribfv (index, pname, (GLfloat*)(uintptr_t)params);

	}


	HL_PRIM void HL_NAME(hl_gl_get_vertex_attribfv) (int index, int pname, double params) {

		glGetVertexAttribfv (index, pname, (GLfloat*)(uintptr_t)params);

	}


	int lime_gl_get_vertex_attribi (int index, int pname) {

		GLint params = 0;
		glGetVertexAttribiv (index, pname, &params);
		return params;

	}


	HL_PRIM int HL_NAME(hl_gl_get_vertex_attribi) (int index, int pname) {

		GLint params = 0;
		glGetVertexAttribiv (index, pname, &params);
		return params;

	}


	void lime_gl_get_vertex_attribiv (int index, int pname, double params) {

		glGetVertexAttribiv (index, pname, (GLint*)(uintptr_t)params);

	}


	HL_PRIM void HL_NAME(hl_gl_get_vertex_attribiv) (int index, int pname, double params) {

		glGetVertexAttribiv (index, pname, (GLint*)(uintptr_t)params);

	}


	int lime_gl_get_vertex_attribii (int index, int pname) {

		GLint params = 0;
		#ifdef LIME_GLES3_API
		glGetVertexAttribIiv (index, pname, &params);
		#endif
		return params;

	}


	HL_PRIM int HL_NAME(hl_gl_get_vertex_attribii) (int index, int pname) {

		GLint params = 0;
		#ifdef LIME_GLES3_API
		glGetVertexAttribIiv (index, pname, &params);
		#endif
		return params;

	}


	void lime_gl_get_vertex_attribiiv (int index, int pname, double params) {

		#ifdef LIME_GLES3_API
		glGetVertexAttribIiv (index, pname, (GLint*)(uintptr_t)params);
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_get_vertex_attribiiv) (int index, int pname, double params) {

		#ifdef LIME_GLES3_API
		glGetVertexAttribIiv (index, pname, (GLint*)(uintptr_t)params);
		#endif

	}


	int lime_gl_get_vertex_attribiui (int index, int pname) {

		GLuint params = 0;
		#ifdef LIME_GLES3_API
		glGetVertexAttribIuiv (index, pname, &params);
		#endif
		return params;

	}


	HL_PRIM int HL_NAME(hl_gl_get_vertex_attribiui) (int index, int pname) {

		GLuint params = 0;
		#ifdef LIME_GLES3_API
		glGetVertexAttribIuiv (index, pname, &params);
		#endif
		return params;

	}


	void lime_gl_get_vertex_attribiuiv (int index, int pname, double params) {

		#ifdef LIME_GLES3_API
		glGetVertexAttribIuiv (index, pname, (GLuint*)(uintptr_t)params);
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_get_vertex_attribiuiv) (int index, int pname, double params) {

		#ifdef LIME_GLES3_API
		glGetVertexAttribIuiv (index, pname, (GLuint*)(uintptr_t)params);
		#endif

	}


	double lime_gl_get_vertex_attrib_pointerv (int index, int pname) {

		uintptr_t result = 0;
		glGetVertexAttribPointerv (index, pname, (void**)result);
		return (double)result;

	}


	HL_PRIM double HL_NAME(hl_gl_get_vertex_attrib_pointerv) (int index, int pname) {

		uintptr_t result = 0;
		glGetVertexAttribPointerv (index, pname, (void**)result);
		return (double)result;

	}


	void lime_gl_hint (int target, int mode) {

		glHint (target, mode);

	}


	HL_PRIM void HL_NAME(hl_gl_hint) (int target, int mode) {

		glHint (target, mode);

	}


	void lime_gl_invalidate_framebuffer (int target, value attachments) {

		#ifdef LIME_GLES3_API
		GLint size = val_array_size (attachments);
		GLenum *_attachments = (GLenum*)alloca (size * sizeof(GLenum));

		for (int i = 0; i < size; i++) {

			_attachments[i] = val_int (val_array_i (attachments, i));

		}

		glInvalidateFramebuffer (target, size, _attachments);
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_invalidate_framebuffer) (int target, varray* attachments) {

		#ifdef LIME_GLES3_API
		GLint size = attachments->size;
		glInvalidateFramebuffer (target, size, (GLenum*)hl_aptr (attachments, int));
		#endif

	}


	void lime_gl_invalidate_sub_framebuffer (int target, value attachments, int x, int y, int width, int height) {

		#ifdef LIME_GLES3_API
		GLint size = val_array_size (attachments);
		GLenum *_attachments = (GLenum*)alloca (size * sizeof(GLenum));

		for (int i = 0; i < size; i++) {

			_attachments[i] = val_int (val_array_i (attachments, i));

		}

		glInvalidateSubFramebuffer (target, size, _attachments, x, y, width, height);
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_invalidate_sub_framebuffer) (int target, varray* attachments, int x, int y, int width, int height) {

		#ifdef LIME_GLES3_API
		GLint size = attachments->size;
		glInvalidateSubFramebuffer (target, size, (GLenum*)hl_aptr (attachments, int), x, y, width, height);
		#endif

	}


	bool lime_gl_is_buffer (int handle) {

		return glIsBuffer (handle);

	}


	HL_PRIM bool HL_NAME(hl_gl_is_buffer) (int handle) {

		return glIsBuffer (handle);

	}


	bool lime_gl_is_enabled (int cap) {

		return glIsEnabled (cap);

	}


	HL_PRIM bool HL_NAME(hl_gl_is_enabled) (int cap) {

		return glIsEnabled (cap);

	}


	bool lime_gl_is_framebuffer (int handle) {

		return glIsFramebuffer (handle);

	}


	HL_PRIM bool HL_NAME(hl_gl_is_framebuffer) (int handle) {

		return glIsFramebuffer (handle);

	}


	bool lime_gl_is_program (int handle) {

		return glIsProgram (handle);

	}


	HL_PRIM bool HL_NAME(hl_gl_is_program) (int handle) {

		return glIsProgram (handle);

	}


	bool lime_gl_is_query (int handle) {

		#ifdef LIME_GLES3_API
		return glIsQuery (handle);
		#else
		return false;
		#endif

	}


	HL_PRIM bool HL_NAME(hl_gl_is_query) (int handle) {

		#ifdef LIME_GLES3_API
		return glIsQuery (handle);
		#else
		return false;
		#endif

	}


	bool lime_gl_is_renderbuffer (int handle) {

		return glIsRenderbuffer (handle);

	}


	HL_PRIM bool HL_NAME(hl_gl_is_renderbuffer) (int handle) {

		return glIsRenderbuffer (handle);

	}


	bool lime_gl_is_sampler (int handle) {

		#ifdef LIME_GLES3_API
		return glIsSampler (handle);
		#else
		return false;
		#endif

	}


	HL_PRIM bool HL_NAME(hl_gl_is_sampler) (int handle) {

		#ifdef LIME_GLES3_API
		return glIsSampler (handle);
		#else
		return false;
		#endif

	}


	bool lime_gl_is_shader (int handle) {

		return glIsShader (handle);

	}


	HL_PRIM bool HL_NAME(hl_gl_is_shader) (int handle) {

		return glIsShader (handle);

	}


	bool lime_gl_is_sync (value handle) {

		#ifdef LIME_GLES3_API
		if (val_is_null (handle)) return false;
		return glIsSync ((GLsync)val_data (handle));
		#else
		return false;
		#endif

	}


	HL_PRIM bool HL_NAME(hl_gl_is_sync) (HL_CFFIPointer* handle) {

		#ifdef LIME_GLES3_API
		if (!handle) return false;
		return glIsSync ((GLsync)handle->ptr);
		#else
		return false;
		#endif

	}


	bool lime_gl_is_texture (int handle) {

		return glIsTexture (handle);

	}


	HL_PRIM bool HL_NAME(hl_gl_is_texture) (int handle) {

		return glIsTexture (handle);

	}


	bool lime_gl_is_transform_feedback (int handle) {

		#ifdef LIME_GLES3_API
		return glIsTransformFeedback (handle);
		#else
		return false;
		#endif

	}


	HL_PRIM bool HL_NAME(hl_gl_is_transform_feedback) (int handle) {

		#ifdef LIME_GLES3_API
		return glIsTransformFeedback (handle);
		#else
		return false;
		#endif

	}


	bool lime_gl_is_vertex_array (int handle) {

		#ifdef LIME_GLES3_API
		return glIsQuery (handle);
		#else
		return false;
		#endif

	}


	HL_PRIM bool HL_NAME(hl_gl_is_vertex_array) (int handle) {

		#ifdef LIME_GLES3_API
		return glIsQuery (handle);
		#else
		return false;
		#endif

	}


	void lime_gl_line_width (float width) {

		glLineWidth (width);

	}


	HL_PRIM void HL_NAME(hl_gl_line_width) (float width) {

		glLineWidth (width);

	}


	void lime_gl_link_program (int program) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glLinkProgram (program);
				GLint status;
				glGetProgramiv(program, GL_LINK_STATUS, &status);
				//printf("[GL] glLinkProgram program %d status: %d\n", program, status);
				if (status == 0) {
					GLint logLen;
					glGetProgramiv(program, GL_INFO_LOG_LENGTH, &logLen);
					if (logLen > 0) {
						char* log = new char[logLen];
						glGetProgramInfoLog(program, logLen, 0, log);
						printf("[GL] Program Link Log: %s\n", log);
						delete[] log;
					} else {
						printf("[GL] Program Link Failed but Log Length is 0. GL Error: %d\n", glGetError());
					}
				}
			});
		} else {
			glLinkProgram (program);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_link_program) (int program) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glLinkProgram (program);
				GLint status;
				glGetProgramiv(program, GL_LINK_STATUS, &status);
				if (status == 0) {
					GLint logLen;
					glGetProgramiv(program, GL_INFO_LOG_LENGTH, &logLen);
					if (logLen > 0) {
						char* log = new char[logLen];
						glGetProgramInfoLog(program, logLen, 0, log);
						printf("[GL] Program Link Log: %s\n", log);
						delete[] log;
					}
				}
			});
		} else {
			glLinkProgram (program);
		}

	}


	double lime_gl_map_buffer_range (int target, double offset, int length, int access) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<double>(__func__, [=] () {
				uintptr_t result = (uintptr_t)glMapBufferRange (target, (GLintptr)(uintptr_t)offset, length, access);
				return (double)result;
			});
		} else {
			uintptr_t result = (uintptr_t)glMapBufferRange (target, (GLintptr)(uintptr_t)offset, length, access);
			return (double)result;
		}
		#else
		return 0;
		#endif

	}


	HL_PRIM double HL_NAME(hl_gl_map_buffer_range) (int target, double offset, int length, int access) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<double>(__func__, [=] () {
				uintptr_t result = (uintptr_t)glMapBufferRange (target, (GLintptr)(uintptr_t)offset, length, access);
				return (double)result;
			});
		} else {
			uintptr_t result = (uintptr_t)glMapBufferRange (target, (GLintptr)(uintptr_t)offset, length, access);
			return (double)result;
		}
		#else
		return 0;
		#endif

	}


	void lime_gl_object_deregister (value object) {
		auto handle = static_cast<value> (DeregisterGLObject (object));
		if (handle) val_gc (handle, 0);
	}


	HL_PRIM void HL_NAME(hl_gl_object_deregister) (void* object) {
		auto* handle = static_cast<HL_CFFIPointer*> (DeregisterGLObject (object));
		if (handle) handle->finalizer = nullptr;
	}


	value lime_gl_object_from_id (int id, int type) {
		auto object = static_cast<value> (FindGLObject (static_cast<GLObjectType> (type), id));
		return object ? object : alloc_null ();
	}


	HL_PRIM void* HL_NAME(hl_gl_object_from_id) (int id, int type) {
		return FindGLObject (static_cast<GLObjectType> (type), id);
	}


	value lime_gl_object_register (int id, int type, value object) {
		value handle = CFFIPointer (object, gc_gl_object);
		RegisterGLObject (object, static_cast<GLObjectType> (type), id, handle);
		return handle;
	}


	HL_PRIM HL_CFFIPointer* HL_NAME(hl_gl_object_register) (int id, int type, void* object) {
		auto* handle = HLCFFIPointer (static_cast<vobj*> (object), (hl_finalizer)gc_gl_object);
		RegisterGLObject (object, static_cast<GLObjectType> (type), id, handle);
		return handle;
	}


	void lime_gl_pause_transform_feedback () {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glPauseTransformFeedback ();
			});
		} else {
			glPauseTransformFeedback ();
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_pause_transform_feedback) () {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glPauseTransformFeedback ();
			});
		} else {
			glPauseTransformFeedback ();
		}
		#endif

	}


	void lime_gl_pixel_storei (int pname, int param) {

		if (pname == GL_UNPACK_ALIGNMENT) s_unpackAlignment = param;
		#ifdef GL_UNPACK_ROW_LENGTH
		else if (pname == GL_UNPACK_ROW_LENGTH) s_unpackRowLength = param;
		#else
		else if (pname == 0x0CF2) s_unpackRowLength = param;
		#endif
		#ifdef GL_UNPACK_SKIP_ROWS
		else if (pname == GL_UNPACK_SKIP_ROWS) s_unpackSkipRows = param;
		#else
		else if (pname == 0x0CF3) s_unpackSkipRows = param;
		#endif
		#ifdef GL_UNPACK_SKIP_PIXELS
		else if (pname == GL_UNPACK_SKIP_PIXELS) s_unpackSkipPixels = param;
		#else
		else if (pname == 0x0CF4) s_unpackSkipPixels = param;
		#endif

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glPixelStorei (pname, param);
			});
		} else {
			glPixelStorei (pname, param);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_pixel_storei) (int pname, int param) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glPixelStorei (pname, param);
			});
		} else {
			glPixelStorei (pname, param);
		}

	}


	void lime_gl_polygon_offset (float factor, float units) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glPolygonOffset (factor, units);
			});
		} else {
			glPolygonOffset (factor, units);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_polygon_offset) (float factor, float units) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glPolygonOffset (factor, units);
			});
		} else {
			glPolygonOffset (factor, units);
		}

	}


	void lime_gl_program_binary (int program, int binaryFormat, double binary, int length) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			auto binaryCopy = CopyGLBytes (binary, length);
			if (binary != 0 && length > 0 && !binaryCopy) return;
			
			QueueGLBuffer (std::move (binaryCopy), [=] (const void* binaryCopy) {
				glProgramBinary (program, binaryFormat, binaryCopy, length);
			});
		} else {
			glProgramBinary (program, binaryFormat, (void*)(uintptr_t)binary, length);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_program_binary) (int program, int binaryFormat, double binary, int length) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			auto binaryCopy = CopyGLBytes (binary, length);
			if (binary != 0 && length > 0 && !binaryCopy) return;
			
			QueueGLBuffer (std::move (binaryCopy), [=] (const void* binaryCopy) {
				glProgramBinary (program, binaryFormat, binaryCopy, length);
			});
		} else {
			glProgramBinary (program, binaryFormat, (void*)(uintptr_t)binary, length);
		}
		#endif

	}


	void lime_gl_program_parameteri (int program, int pname, int value) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glProgramParameteri (program, pname, value);
			});
		} else {
			glProgramParameteri (program, pname, value);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_program_parameteri) (int program, int pname, int value) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glProgramParameteri (program, pname, value);
			});
		} else {
			glProgramParameteri (program, pname, value);
		}
		#endif

	}


	void lime_gl_read_buffer (int src) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glReadBuffer (src);
			});
		} else {
			glReadBuffer (src);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_read_buffer) (int src) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glReadBuffer (src);
			});
		} else {
			glReadBuffer (src);
		}
		#endif

	}


	void lime_gl_read_pixels (int x, int y, int width, int height, int format, int type, double pixels) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			// This MUST be synchronous because we are reading back to CPU memory provided by the caller
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glReadPixels (x, y, width, height, format, type, (void*)(uintptr_t)pixels);
			});
		} else {
			glReadPixels (x, y, width, height, format, type, (void*)(uintptr_t)pixels);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_read_pixels) (int x, int y, int width, int height, int format, int type, double pixels) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glReadPixels (x, y, width, height, format, type, (void*)(uintptr_t)pixels);
			});
		} else {
			glReadPixels (x, y, width, height, format, type, (void*)(uintptr_t)pixels);
		}

	}


	void lime_gl_release_shader_compiler () {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glReleaseShaderCompiler ();
			});
		} else {
			glReleaseShaderCompiler ();
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_release_shader_compiler) () {

		#ifdef LIME_GLES3_API
		glReleaseShaderCompiler ();
		#endif

	}


	void lime_gl_renderbuffer_storage (int target, int internalformat, int width, int height) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glRenderbufferStorage (target, internalformat, width, height);
			});
		} else {
			glRenderbufferStorage (target, internalformat, width, height);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_renderbuffer_storage) (int target, int internalformat, int width, int height) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glRenderbufferStorage (target, internalformat, width, height);
			});
		} else {
			glRenderbufferStorage (target, internalformat, width, height);
		}

	}


	void lime_gl_renderbuffer_storage_multisample (int target, int samples, int internalformat, int width, int height) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glRenderbufferStorageMultisample (target, samples, internalformat, width, height);
			});
		} else {
			glRenderbufferStorageMultisample (target, samples, internalformat, width, height);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_renderbuffer_storage_multisample) (int target, int samples, int internalformat, int width, int height) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glRenderbufferStorageMultisample (target, samples, internalformat, width, height);
			});
		} else {
			glRenderbufferStorageMultisample (target, samples, internalformat, width, height);
		}
		#endif

	}


	void lime_gl_resume_transform_feedback () {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glResumeTransformFeedback ();
			});
		} else {
			glResumeTransformFeedback ();
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_resume_transform_feedback) () {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glResumeTransformFeedback ();
			});
		} else {
			glResumeTransformFeedback ();
		}
		#endif

	}


	void lime_gl_sample_coverage (float val, bool invert) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glSampleCoverage (val, invert);
			});
		} else {
			glSampleCoverage (val, invert);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_sample_coverage) (float val, bool invert) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glSampleCoverage (val, invert);
			});
		} else {
			glSampleCoverage (val, invert);
		}
		#endif

	}


	void lime_gl_sampler_parameterf (int sampler, int pname, float param) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glSamplerParameterf (sampler, pname, param);
			});
		} else {
			glSamplerParameterf (sampler, pname, param);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_sampler_parameterf) (int sampler, int pname, float param) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glSamplerParameterf (sampler, pname, param);
			});
		} else {
			glSamplerParameterf (sampler, pname, param);
		}
		#endif

	}


	void lime_gl_sampler_parameteri (int sampler, int pname, int param) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glSamplerParameteri (sampler, pname, param);
			});
		} else {
			glSamplerParameteri (sampler, pname, param);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_sampler_parameteri) (int sampler, int pname, int param) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glSamplerParameteri (sampler, pname, param);
			});
		} else {
			glSamplerParameteri (sampler, pname, param);
		}
		#endif

	}


	void lime_gl_scissor (int x, int y, int width, int height) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glScissor (x, y, width, height);
			});
		} else {
			glScissor (x, y, width, height);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_scissor) (int x, int y, int width, int height) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glScissor (x, y, width, height);
			});
		} else {
			glScissor (x, y, width, height);
		}

	}


	void lime_gl_shader_binary (value shaders, int binaryformat, double binary, int length) {

		#ifdef LIME_GLES3_API
		GLsizei size = val_array_size (shaders);
		std::unique_ptr<GLenum[]> shadersCopy (new GLenum[size]);

		for (int i = 0; i < size; i++) {

			shadersCopy[i] = val_int (val_array_i (shaders, i));

		}

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			auto binaryCopy = CopyGLBytes (binary, length);
			if (binary != 0 && length > 0 && !binaryCopy) return;

			using BinaryData = std::pair<std::unique_ptr<GLenum[]>, GLBytes>;
			QueueGLCommand (BinaryData (std::move (shadersCopy), std::move (binaryCopy)),
				[=] (const BinaryData& data) {
					glShaderBinary (size, data.first.get (), binaryformat, data.second.get (), length);
				});
		} else {
			glShaderBinary (size, shadersCopy.get (), binaryformat, (void*)(uintptr_t)binary, length);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_shader_binary) (varray* shaders, int binaryformat, double binary, int length) {

		#ifdef LIME_GLES3_API
		GLsizei size = shaders->size;
		std::unique_ptr<GLenum[]> shadersCopy (new GLenum[size]);
		
		GLenum* src = (GLenum*)hl_aptr (shaders, int);
		for(int i=0; i<size; i++) shadersCopy[i] = src[i];

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			auto binaryCopy = CopyGLBytes (binary, length);
			if (binary != 0 && length > 0 && !binaryCopy) return;

			using BinaryData = std::pair<std::unique_ptr<GLenum[]>, GLBytes>;
			QueueGLCommand (BinaryData (std::move (shadersCopy), std::move (binaryCopy)),
				[=] (const BinaryData& data) {
					glShaderBinary (size, data.first.get (), binaryformat, data.second.get (), length);
				});
		} else {
			glShaderBinary (size, shadersCopy.get (), binaryformat, (void*)(uintptr_t)binary, length);
		}
		#endif

	}


	void lime_gl_shader_source (int handle, HxString source) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::string sourceStr(source.__s);
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				const char* s = sourceStr.c_str();
				glShaderSource (handle, 1, &s, 0);
			});
		} else {
			glShaderSource (handle, 1, &source.__s, 0);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_shader_source) (int handle, hl_vstring* source) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::string sourceStr = source ? (char*)hl_to_utf8(source->bytes) : "";
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				const char* s = sourceStr.c_str();
				glShaderSource (handle, 1, &s, 0);
			});
		} else {
			const char* _source = source ? hl_to_utf8 (source->bytes) : NULL;
			glShaderSource (handle, 1, (const char**)&_source, 0);
		}

	}


	void lime_gl_stencil_func (int func, int ref, int mask) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glStencilFunc (func, ref, mask);
			});
		} else {
			glStencilFunc (func, ref, mask);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_stencil_func) (int func, int ref, int mask) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glStencilFunc (func, ref, mask);
			});
		} else {
			glStencilFunc (func, ref, mask);
		}

	}


	void lime_gl_stencil_func_separate (int face, int func, int ref, int mask) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glStencilFuncSeparate (face, func, ref, mask);
			});
		} else {
			glStencilFuncSeparate (face, func, ref, mask);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_stencil_func_separate) (int face, int func, int ref, int mask) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glStencilFuncSeparate (face, func, ref, mask);
			});
		} else {
			glStencilFuncSeparate (face, func, ref, mask);
		}

	}


	void lime_gl_stencil_mask (int mask) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glStencilMask (mask);
			});
		} else {
			glStencilMask (mask);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_stencil_mask) (int mask) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glStencilMask (mask);
			});
		} else {
			glStencilMask (mask);
		}

	}


	void lime_gl_stencil_mask_separate (int face, int mask) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glStencilMaskSeparate (face, mask);
			});
		} else {
			glStencilMaskSeparate (face, mask);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_stencil_mask_separate) (int face, int mask) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glStencilMaskSeparate (face, mask);
			});
		} else {
			glStencilMaskSeparate (face, mask);
		}

	}


	void lime_gl_stencil_op (int sfail, int dpfail, int dppass) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glStencilOp (sfail, dpfail, dppass);
			});
		} else {
			glStencilOp (sfail, dpfail, dppass);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_stencil_op) (int sfail, int dpfail, int dppass) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glStencilOp (sfail, dpfail, dppass);
			});
		} else {
			glStencilOp (sfail, dpfail, dppass);
		}

	}


	void lime_gl_stencil_op_separate (int face, int sfail, int dpfail, int dppass) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glStencilOpSeparate (face, sfail, dpfail, dppass);
			});
		} else {
			glStencilOpSeparate (face, sfail, dpfail, dppass);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_stencil_op_separate) (int face, int sfail, int dpfail, int dppass) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glStencilOpSeparate (face, sfail, dpfail, dppass);
			});
		} else {
			glStencilOpSeparate (face, sfail, dpfail, dppass);
		}

	}


	namespace {
		constexpr GLenum pixelUnpackBuffer = 0x88EC;
		constexpr GLenum pixelUnpackBufferBinding = 0x88EF;
		constexpr GLenum unpackRowLength = 0x0CF2;
		constexpr GLenum unpackSkipRows = 0x0CF3;
		constexpr GLenum unpackSkipPixels = 0x0CF4;
		constexpr GLenum bgraFormat = 0x80E1;

		class PackedTextureUpload {
		public:
			PackedTextureUpload (int internalFormat, int width, int height, int format)
				: internalFormat (internalFormat), width (width), height (height), format (format) {}

			std::uint64_t byteLength () const {
				if (width <= 0 || height <= 0 || (format != GL_RGBA && format != bgraFormat)) return 0;
				return static_cast<std::uint64_t> (width) * height * 4;
			}

			void operator() (const void* pixels) const {
				const char* version = reinterpret_cast<const char*> (glGetString (GL_VERSION));
				if (!version) return;
				const char* digits = std::strpbrk (version, "0123456789");
				int major = 0;
				int minor = 0;
				if (digits) std::sscanf (digits, "%d.%d", &major, &minor);

				const bool embedded = std::strncmp (version, "OpenGL ES", 9) == 0;
				const bool unpackRows = !embedded || major >= 3 || SDL_GL_ExtensionSupported ("GL_EXT_unpack_subimage");
				const bool unpackBuffer = major >= 3 || (embedded
					? SDL_GL_ExtensionSupported ("GL_NV_pixel_buffer_object")
					: (major == 2 && minor >= 1) || SDL_GL_ExtensionSupported ("GL_ARB_pixel_buffer_object")
						|| SDL_GL_ExtensionSupported ("GL_EXT_pixel_buffer_object"));

				// The caller supplies packed CPU pixels, independently of the context's unpack state.
				GLint buffer = 0;
				if (unpackBuffer) {
					glGetIntegerv (pixelUnpackBufferBinding, &buffer);
					if (buffer) glBindBuffer (pixelUnpackBuffer, 0);
				}
				const GLenum unpackModes[] = {GL_UNPACK_ALIGNMENT, unpackRowLength, unpackSkipRows, unpackSkipPixels};
				const GLint packedValues[] = {4, 0, 0, 0};
				GLint savedValues[4] = {};
				const int modeCount = unpackRows ? 4 : 1;
				for (int index = 0; index < modeCount; ++index) {
					glGetIntegerv (unpackModes[index], &savedValues[index]);
					if (savedValues[index] != packedValues[index]) glPixelStorei (unpackModes[index], packedValues[index]);
				}
				glTexImage2D (GL_TEXTURE_2D, 0, internalFormat, width, height, 0, format, GL_UNSIGNED_BYTE, pixels);
				for (int index = 0; index < modeCount; ++index) {
					if (savedValues[index] != packedValues[index]) glPixelStorei (unpackModes[index], savedValues[index]);
				}
				if (buffer) glBindBuffer (pixelUnpackBuffer, buffer);
			}

		private:
			const int internalFormat;
			const int width;
			const int height;
			const int format;
		};
	}

	bool lime_gl_queue_packed_texture_image_2d (int internalFormat, int width, int height, int format, value buffer, int offset, int length) {
		if (!OpenGLBindings::renderThread || !OpenGLBindings::isMultiThreaded || !OpenGLBindings::CanRender ()) return false;

		const PackedTextureUpload upload (internalFormat, width, height, format);
		const auto byteLength = upload.byteLength ();
		if (offset < 0 || length <= 0 || byteLength == 0 || byteLength > static_cast<std::uint64_t> (length)) return false;

		Bytes bytes (buffer);
		if (!bytes.b || offset > bytes.length || length > bytes.length - offset) return false;

		GLBytes pixels (std::malloc (static_cast<std::size_t> (byteLength)), std::free);
		if (!pixels) return false;
		memcpy (pixels.get (), bytes.b + offset, static_cast<std::size_t> (byteLength));
		return QueueGLBuffer (std::move (pixels), upload);
	}


	void lime_gl_tex_image_2d (int target, int level, int internalformat, int width, int height, int border, int format, int type, double data) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			void* srcPtr = (void*)(uintptr_t)data;
			if (srcPtr == nullptr || s_pixelUnpackBuffer != 0) {
				OpenGLBindings::renderThread->PushCommand ([=] () {
					glTexImage2D (target, level, internalformat, width, height, border, format, type, srcPtr);
				});
				return;
			}

			size_t byteSize = lime_gl_calc_image_bytes (width, height, format, type);
			if (byteSize > 0) {
				std::vector<unsigned char>* stage = lime_gl_acquire_stage_buf (byteSize);
				std::memcpy (stage->data (), srcPtr, byteSize);
				OpenGLBindings::renderThread->PushCommand ([=] () {
					glTexImage2D (target, level, internalformat, width, height, border, format, type, stage->data ());
					lime_gl_release_stage_buf (stage);
				});
				return;
			}

			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glTexImage2D (target, level, internalformat, width, height, border, format, type, srcPtr);
			});
		} else {
			glTexImage2D (target, level, internalformat, width, height, border, format, type, (void*)(uintptr_t)data);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_tex_image_2d) (int target, int level, int internalformat, int width, int height, int border, int format, int type, double data) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			if ((void*)(uintptr_t)data == nullptr) {
				OpenGLBindings::renderThread->PushCommand ([=] () {
					glTexImage2D (target, level, internalformat, width, height, border, format, type, nullptr);
				});
			} else {
				OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
					glTexImage2D (target, level, internalformat, width, height, border, format, type, (void*)(uintptr_t)data);
				});
			}
		} else {
			glTexImage2D (target, level, internalformat, width, height, border, format, type, (void*)(uintptr_t)data);
		}

	}


	void lime_gl_tex_image_3d (int target, int level, int internalformat, int width, int height, int depth, int border, int format, int type, double data) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			if ((void*)(uintptr_t)data == nullptr) {
				OpenGLBindings::renderThread->PushCommand ([=] () {
					glTexImage3D (target, level, internalformat, width, height, depth, border, format, type, nullptr);
				});
			} else {
				OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
					glTexImage3D (target, level, internalformat, width, height, depth, border, format, type, (void*)(uintptr_t)data);
				});
			}
		} else {
			glTexImage3D (target, level, internalformat, width, height, depth, border, format, type, (void*)(uintptr_t)data);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_tex_image_3d) (int target, int level, int internalformat, int width, int height, int depth, int border, int format, int type, double data) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			if ((void*)(uintptr_t)data == nullptr) {
				OpenGLBindings::renderThread->PushCommand ([=] () {
					glTexImage3D (target, level, internalformat, width, height, depth, border, format, type, nullptr);
				});
			} else {
				OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
					glTexImage3D (target, level, internalformat, width, height, depth, border, format, type, (void*)(uintptr_t)data);
				});
			}
		} else {
			glTexImage3D (target, level, internalformat, width, height, depth, border, format, type, (void*)(uintptr_t)data);
		}
		#endif

	}


	void lime_gl_tex_parameterf (int target, int pname, float param) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glTexParameterf (target, pname, param);
			});
		} else {
			glTexParameterf (target, pname, param);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_tex_parameterf) (int target, int pname, float param) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glTexParameterf (target, pname, param);
			});
		} else {
			glTexParameterf (target, pname, param);
		}

	}


	void lime_gl_tex_parameteri (int target, int pname, int param) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glTexParameteri (target, pname, param);
			});
		} else {
			glTexParameteri (target, pname, param);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_tex_parameteri) (int target, int pname, int param) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glTexParameteri (target, pname, param);
			});
		} else {
			glTexParameteri (target, pname, param);
		}

	}


	void lime_gl_tex_storage_2d (int target, int level, int internalformat, int width, int height) {

		#ifdef LIME_GLES3_API
		glTexStorage2D (target, level, internalformat, width, height);
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_tex_storage_2d) (int target, int level, int internalformat, int width, int height) {

		#ifdef LIME_GLES3_API
		glTexStorage2D (target, level, internalformat, width, height);
		#endif

	}


	void lime_gl_tex_storage_3d (int target, int level, int internalformat, int width, int height, int depth) {

		#ifdef LIME_GLES3_API
		glTexStorage3D (target, level, internalformat, width, height, depth);
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_tex_storage_3d) (int target, int level, int internalformat, int width, int height, int depth) {

		#ifdef LIME_GLES3_API
		glTexStorage3D (target, level, internalformat, width, height, depth);
		#endif

	}


	void lime_gl_tex_sub_image_2d (int target, int level, int xoffset, int yoffset, int width, int height, int format, int type, double data) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			void* srcPtr = (void*)(uintptr_t)data;
			if (srcPtr == nullptr || s_pixelUnpackBuffer != 0) {
				OpenGLBindings::renderThread->PushCommand ([=] () {
					glTexSubImage2D (target, level, xoffset, yoffset, width, height, format, type, srcPtr);
				});
				return;
			}

			size_t byteSize = lime_gl_calc_image_bytes (width, height, format, type);
			if (byteSize > 0) {
				std::vector<unsigned char>* stage = lime_gl_acquire_stage_buf (byteSize);
				std::memcpy (stage->data (), srcPtr, byteSize);
				OpenGLBindings::renderThread->PushCommand ([=] () {
					glTexSubImage2D (target, level, xoffset, yoffset, width, height, format, type, stage->data ());
					lime_gl_release_stage_buf (stage);
				});
				return;
			}

			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glTexSubImage2D (target, level, xoffset, yoffset, width, height, format, type, srcPtr);
			});
		} else {
			glTexSubImage2D (target, level, xoffset, yoffset, width, height, format, type, (void*)(uintptr_t)data);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_tex_sub_image_2d) (int target, int level, int xoffset, int yoffset, int width, int height, int format, int type, double data) {

		glTexSubImage2D (target, level, xoffset, yoffset, width, height, format, type, (void*)(uintptr_t)data);

	}


	void lime_gl_tex_sub_image_3d (int target, int level, int xoffset, int yoffset, int zoffset, int width, int height, int depth, int format, int type, double data) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glTexSubImage3D (target, level, xoffset, yoffset, zoffset, width, height, depth, format, type, (void*)(uintptr_t)data);
			});
		} else {
			glTexSubImage3D (target, level, xoffset, yoffset, zoffset, width, height, depth, format, type, (void*)(uintptr_t)data);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_tex_sub_image_3d) (int target, int level, int xoffset, int yoffset, int zoffset, int width, int height, int depth, int format, int type, double data) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->RunCommandAndWait<void>(__func__, [=] () {
				glTexSubImage3D (target, level, xoffset, yoffset, zoffset, width, height, depth, format, type, (void*)(uintptr_t)data);
			});
		} else {
			glTexSubImage3D (target, level, xoffset, yoffset, zoffset, width, height, depth, format, type, (void*)(uintptr_t)data);
		}
		#endif

	}


	void lime_gl_transform_feedback_varyings (int program, value varyings, int bufferMode) {

		#ifdef LIME_GLES3_API
		GLsizei size = val_array_size (varyings);
		
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::vector<std::string> names;
			names.reserve (size);
			for (int index = 0; index < size; ++index) {
				names.emplace_back (val_string (val_array_i (varyings, index)));
			}

			QueueGLCommand (std::move (names), [=] (const std::vector<std::string>& ownedNames) {
				std::vector<const GLchar*> pointers;
				pointers.reserve (ownedNames.size ());
				for (const auto& name : ownedNames) pointers.push_back (name.c_str ());
				glTransformFeedbackVaryings (program, size, pointers.data (), bufferMode);
			});
		} else {
			const char **_varyings = (const char**)alloca (size * sizeof(const char*));

			for (int i = 0; i < size; i++) {
				_varyings[i] = val_string (val_array_i (varyings, i));
			}

			glTransformFeedbackVaryings (program, size, _varyings, bufferMode);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_transform_feedback_varyings) (int program, varray* varyings, int bufferMode) {

		#ifdef LIME_GLES3_API
		GLsizei size = varyings->size;
		glTransformFeedbackVaryings (program, size, (const char**)hl_aptr (varyings, int), bufferMode);
		#endif

	}


	void lime_gl_uniform1f (int location, float v0) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUniform1f (location, v0);
			});
		} else {
			glUniform1f (location, v0);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_uniform1f) (int location, float v0) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUniform1f (location, v0);
			});
		} else {
			glUniform1f (location, v0);
		}

	}


	void lime_gl_uniform1fv (int location, int count, double _value) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniform1fv (location, count, dataCopy);
			});
		} else {
			glUniform1fv (location, count, (GLfloat*)(uintptr_t)_value);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_uniform1fv) (int location, int count, double _value) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniform1fv (location, count, dataCopy);
			});
		} else {
			glUniform1fv (location, count, (GLfloat*)(uintptr_t)_value);
		}

	}


	void lime_gl_uniform1i (int location, int v0) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUniform1i (location, v0);
			});
		} else {
			glUniform1i (location, v0);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_uniform1i) (int location, int v0) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUniform1i (location, v0);
			});
		} else {
			glUniform1i (location, v0);
		}

	}


	void lime_gl_uniform1iv (int location, int count, double _value) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * sizeof(GLint);
			std::unique_ptr<GLint[]> dataCopy (new GLint[count]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLint* dataCopy) {
				glUniform1iv (location, count, dataCopy);
			});
		} else {
			glUniform1iv (location, count, (GLint*)(uintptr_t)_value);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_uniform1iv) (int location, int count, double _value) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * sizeof(GLint);
			std::unique_ptr<GLint[]> dataCopy (new GLint[count]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLint* dataCopy) {
				glUniform1iv (location, count, dataCopy);
			});
		} else {
			glUniform1iv (location, count, (GLint*)(uintptr_t)_value);
		}

	}


	void lime_gl_uniform1ui (int location, int v0) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUniform1ui (location, v0);
			});
		} else {
			glUniform1ui (location, v0);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_uniform1ui) (int location, int v0) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUniform1ui (location, v0);
			});
		} else {
			glUniform1ui (location, v0);
		}
		#endif

	}


	void lime_gl_uniform1uiv (int location, int count, double _value) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * sizeof(GLuint);
			std::unique_ptr<GLuint[]> dataCopy (new GLuint[count]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLuint* dataCopy) {
				glUniform1uiv (location, count, dataCopy);
			});
		} else {
			glUniform1uiv (location, count, (GLuint*)(uintptr_t)_value);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_uniform1uiv) (int location, int count, double _value) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * sizeof(GLuint);
			std::unique_ptr<GLuint[]> dataCopy (new GLuint[count]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLuint* dataCopy) {
				glUniform1uiv (location, count, dataCopy);
			});
		} else {
			glUniform1uiv (location, count, (GLuint*)(uintptr_t)_value);
		}
		#endif

	}


	void lime_gl_uniform2f (int location, float v0, float v1) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUniform2f (location, v0, v1);
			});
		} else {
			glUniform2f (location, v0, v1);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_uniform2f) (int location, float v0, float v1) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUniform2f (location, v0, v1);
			});
		} else {
			glUniform2f (location, v0, v1);
		}

	}


	void lime_gl_uniform2fv (int location, int count, double _value) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 2 * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count * 2]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniform2fv (location, count, dataCopy);
			});
		} else {
			glUniform2fv (location, count, (GLfloat*)(uintptr_t)_value);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_uniform2fv) (int location, int count, double _value) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 2 * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count * 2]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniform2fv (location, count, dataCopy);
			});
		} else {
			glUniform2fv (location, count, (GLfloat*)(uintptr_t)_value);
		}

	}


	void lime_gl_uniform2i (int location, int v0, int v1) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUniform2i (location, v0, v1);
			});
		} else {
			glUniform2i (location, v0, v1);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_uniform2i) (int location, int v0, int v1) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUniform2i (location, v0, v1);
			});
		} else {
			glUniform2i (location, v0, v1);
		}

	}


	void lime_gl_uniform2iv (int location, int count, double _value) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 2 * sizeof(GLint);
			std::unique_ptr<GLint[]> dataCopy (new GLint[count * 2]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLint* dataCopy) {
				glUniform2iv (location, count, dataCopy);
			});
		} else {
			glUniform2iv (location, count, (GLint*)(uintptr_t)_value);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_uniform2iv) (int location, int count, double _value) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 2 * sizeof(GLint);
			std::unique_ptr<GLint[]> dataCopy (new GLint[count * 2]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLint* dataCopy) {
				glUniform2iv (location, count, dataCopy);
			});
		} else {
			glUniform2iv (location, count, (GLint*)(uintptr_t)_value);
		}

	}


	void lime_gl_uniform2ui (int location, int v0, int v1) {

		#ifdef LIME_GLES3_API
		glUniform2ui (location, v0, v1);
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_uniform2ui) (int location, int v0, int v1) {

		#ifdef LIME_GLES3_API
		glUniform2ui (location, v0, v1);
		#endif

	}


	void lime_gl_uniform2uiv (int location, int count, double _value) {

		#ifdef LIME_GLES3_API
		glUniform2uiv (location, count, (GLuint*)(uintptr_t)_value);
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_uniform2uiv) (int location, int count, double _value) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 2 * sizeof(GLuint);
			std::unique_ptr<GLuint[]> dataCopy (new GLuint[count * 2]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLuint* dataCopy) {
				glUniform2uiv (location, count, dataCopy);
			});
		} else {
			glUniform2uiv (location, count, (GLuint*)(uintptr_t)_value);
		}
		#endif

	}


	void lime_gl_uniform3f (int location, float v0, float v1, float v2) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUniform3f (location, v0, v1, v2);
			});
		} else {
			glUniform3f (location, v0, v1, v2);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_uniform3f) (int location, float v0, float v1, float v2) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUniform3f (location, v0, v1, v2);
			});
		} else {
			glUniform3f (location, v0, v1, v2);
		}

	}


	void lime_gl_uniform3fv (int location, int count, double _value) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 3 * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count * 3]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniform3fv (location, count, dataCopy);
			});
		} else {
			glUniform3fv (location, count, (GLfloat*)(uintptr_t)_value);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_uniform3fv) (int location, int count, double _value) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 3 * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count * 3]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniform3fv (location, count, dataCopy);
			});
		} else {
			glUniform3fv (location, count, (GLfloat*)(uintptr_t)_value);
		}

	}


	void lime_gl_uniform3i (int location, int v0, int v1, int v2) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUniform3i (location, v0, v1, v2);
			});
		} else {
			glUniform3i (location, v0, v1, v2);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_uniform3i) (int location, int v0, int v1, int v2) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUniform3i (location, v0, v1, v2);
			});
		} else {
			glUniform3i (location, v0, v1, v2);
		}

	}


	void lime_gl_uniform3iv (int location, int count, double _value) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 3 * sizeof(GLint);
			std::unique_ptr<GLint[]> dataCopy (new GLint[count * 3]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLint* dataCopy) {
				glUniform3iv (location, count, dataCopy);
			});
		} else {
			glUniform3iv (location, count, (GLint*)(uintptr_t)_value);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_uniform3iv) (int location, int count, double _value) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 3 * sizeof(GLint);
			std::unique_ptr<GLint[]> dataCopy (new GLint[count * 3]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLint* dataCopy) {
				glUniform3iv (location, count, dataCopy);
			});
		} else {
			glUniform3iv (location, count, (GLint*)(uintptr_t)_value);
		}

	}


	void lime_gl_uniform3ui (int location, int v0, int v1, int v2) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUniform3ui (location, v0, v1, v2);
			});
		} else {
			glUniform3ui (location, v0, v1, v2);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_uniform3ui) (int location, int v0, int v1, int v2) {

		#ifdef LIME_GLES3_API
		glUniform3ui (location, v0, v1, v2);
		#endif

	}


	void lime_gl_uniform3uiv (int location, int count, double _value) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 3 * sizeof(GLuint);
			std::unique_ptr<GLuint[]> dataCopy (new GLuint[count * 3]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLuint* dataCopy) {
				glUniform3uiv (location, count, dataCopy);
			});
		} else {
			glUniform3uiv (location, count, (GLuint*)(uintptr_t)_value);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_uniform3uiv) (int location, int count, double _value) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 3 * sizeof(GLuint);
			std::unique_ptr<GLuint[]> dataCopy (new GLuint[count * 3]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLuint* dataCopy) {
				glUniform3uiv (location, count, dataCopy);
			});
		} else {
			glUniform3uiv (location, count, (GLuint*)(uintptr_t)_value);
		}
		#endif

	}


	void lime_gl_uniform4f (int location, float v0, float v1, float v2, float v3) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUniform4f (location, v0, v1, v2, v3);
			});
		} else {
			glUniform4f (location, v0, v1, v2, v3);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_uniform4f) (int location, float v0, float v1, float v2, float v3) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUniform4f (location, v0, v1, v2, v3);
			});
		} else {
			glUniform4f (location, v0, v1, v2, v3);
		}

	}


	void lime_gl_uniform4fv (int location, int count, double _value) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 4 * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count * 4]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniform4fv (location, count, dataCopy);
			});
		} else {
			glUniform4fv (location, count, (GLfloat*)(uintptr_t)_value);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_uniform4fv) (int location, int count, double _value) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 4 * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count * 4]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniform4fv (location, count, dataCopy);
			});
		} else {
			glUniform4fv (location, count, (GLfloat*)(uintptr_t)_value);
		}

	}


	void lime_gl_uniform4i (int location, int v0, int v1, int v2, int v3) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUniform4i (location, v0, v1, v2, v3);
			});
		} else {
			glUniform4i (location, v0, v1, v2, v3);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_uniform4i) (int location, int v0, int v1, int v2, int v3) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUniform4i (location, v0, v1, v2, v3);
			});
		} else {
			glUniform4i (location, v0, v1, v2, v3);
		}

	}


	void lime_gl_uniform4iv (int location, int count, double _value) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 4 * sizeof(GLint);
			std::unique_ptr<GLint[]> dataCopy (new GLint[count * 4]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLint* dataCopy) {
				glUniform4iv (location, count, dataCopy);
			});
		} else {
			glUniform4iv (location, count, (GLint*)(uintptr_t)_value);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_uniform4iv) (int location, int count, double _value) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 4 * sizeof(GLint);
			std::unique_ptr<GLint[]> dataCopy (new GLint[count * 4]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLint* dataCopy) {
				glUniform4iv (location, count, dataCopy);
			});
		} else {
			glUniform4iv (location, count, (GLint*)(uintptr_t)_value);
		}

	}


	void lime_gl_uniform4ui (int location, int v0, int v1, int v2, int v3) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUniform4ui (location, v0, v1, v2, v3);
			});
		} else {
			glUniform4ui (location, v0, v1, v2, v3);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_uniform4ui) (int location, int v0, int v1, int v2, int v3) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUniform4ui (location, v0, v1, v2, v3);
			});
		} else {
			glUniform4ui (location, v0, v1, v2, v3);
		}
		#endif

	}


	void lime_gl_uniform4uiv (int location, int count, double _value) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 4 * sizeof(GLuint);
			std::unique_ptr<GLuint[]> dataCopy (new GLuint[count * 4]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLuint* dataCopy) {
				glUniform4uiv (location, count, dataCopy);
			});
		} else {
			glUniform4uiv (location, count, (GLuint*)(uintptr_t)_value);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_uniform4uiv) (int location, int count, double _value) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 4 * sizeof(GLuint);
			std::unique_ptr<GLuint[]> dataCopy (new GLuint[count * 4]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLuint* dataCopy) {
				glUniform4uiv (location, count, dataCopy);
			});
		} else {
			glUniform4uiv (location, count, (GLuint*)(uintptr_t)_value);
		}
		#endif

	}


	void lime_gl_uniform_block_binding (int program, int uniformBlockIndex, int uniformBlockBinding) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUniformBlockBinding (program, uniformBlockIndex, uniformBlockBinding);
			});
		} else {
			glUniformBlockBinding (program, uniformBlockIndex, uniformBlockBinding);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_uniform_block_binding) (int program, int uniformBlockIndex, int uniformBlockBinding) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUniformBlockBinding (program, uniformBlockIndex, uniformBlockBinding);
			});
		} else {
			glUniformBlockBinding (program, uniformBlockIndex, uniformBlockBinding);
		}
		#endif

	}


	void lime_gl_uniform_matrix2fv (int location, int count, bool transpose, double _value) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 2 * 2 * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count * 2 * 2]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniformMatrix2fv (location, count, transpose, dataCopy);
			});
		} else {
			glUniformMatrix2fv (location, count, transpose, (GLfloat*)(uintptr_t)_value);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_uniform_matrix2fv) (int location, int count, bool transpose, double _value) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 2 * 2 * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count * 2 * 2]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniformMatrix2fv (location, count, transpose, dataCopy);
			});
		} else {
			glUniformMatrix2fv (location, count, transpose, (GLfloat*)(uintptr_t)_value);
		}

	}


	void lime_gl_uniform_matrix2x3fv (int location, int count, bool transpose, double _value) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 2 * 3 * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count * 2 * 3]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniformMatrix2x3fv (location, count, transpose, dataCopy);
			});
		} else {
			glUniformMatrix2x3fv (location, count, transpose, (GLfloat*)(uintptr_t)_value);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_uniform_matrix2x3fv) (int location, int count, bool transpose, double _value) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 2 * 3 * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count * 2 * 3]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniformMatrix2x3fv (location, count, transpose, dataCopy);
			});
		} else {
			glUniformMatrix2x3fv (location, count, transpose, (GLfloat*)(uintptr_t)_value);
		}
		#endif

	}


	void lime_gl_uniform_matrix2x4fv (int location, int count, bool transpose, double _value) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 2 * 4 * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count * 2 * 4]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniformMatrix2x4fv (location, count, transpose, dataCopy);
			});
		} else {
			glUniformMatrix2x4fv (location, count, transpose, (GLfloat*)(uintptr_t)_value);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_uniform_matrix2x4fv) (int location, int count, bool transpose, double _value) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 2 * 4 * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count * 2 * 4]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniformMatrix2x4fv (location, count, transpose, dataCopy);
			});
		} else {
			glUniformMatrix2x4fv (location, count, transpose, (GLfloat*)(uintptr_t)_value);
		}
		#endif

	}


	void lime_gl_uniform_matrix3fv (int location, int count, bool transpose, double _value) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 3 * 3 * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count * 3 * 3]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniformMatrix3fv (location, count, transpose, dataCopy);
			});
		} else {
			glUniformMatrix3fv (location, count, transpose, (GLfloat*)(uintptr_t)_value);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_uniform_matrix3fv) (int location, int count, bool transpose, double _value) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 3 * 3 * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count * 3 * 3]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniformMatrix3fv (location, count, transpose, dataCopy);
			});
		} else {
			glUniformMatrix3fv (location, count, transpose, (GLfloat*)(uintptr_t)_value);
		}

	}


	void lime_gl_uniform_matrix3x2fv (int location, int count, bool transpose, double _value) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 3 * 2 * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count * 3 * 2]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniformMatrix3x2fv (location, count, transpose, dataCopy);
			});
		} else {
			glUniformMatrix3x2fv (location, count, transpose, (GLfloat*)(uintptr_t)_value);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_uniform_matrix3x2fv) (int location, int count, bool transpose, double _value) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 3 * 2 * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count * 3 * 2]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniformMatrix3x2fv (location, count, transpose, dataCopy);
			});
		} else {
			glUniformMatrix3x2fv (location, count, transpose, (GLfloat*)(uintptr_t)_value);
		}
		#endif

	}


	void lime_gl_uniform_matrix3x4fv (int location, int count, bool transpose, double _value) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 3 * 4 * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count * 3 * 4]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniformMatrix3x4fv (location, count, transpose, dataCopy);
			});
		} else {
			glUniformMatrix3x4fv (location, count, transpose, (GLfloat*)(uintptr_t)_value);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_uniform_matrix3x4fv) (int location, int count, bool transpose, double _value) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 3 * 4 * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count * 3 * 4]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniformMatrix3x4fv (location, count, transpose, dataCopy);
			});
		} else {
			glUniformMatrix3x4fv (location, count, transpose, (GLfloat*)(uintptr_t)_value);
		}
		#endif

	}


	void lime_gl_uniform_matrix4fv (int location, int count, bool transpose, double _value) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 16;
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[dataSize]);
			// Ensure we copy the full data. _value is a pointer to the start of the array.
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize * sizeof(GLfloat));
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniformMatrix4fv (location, count, transpose, dataCopy);
			});
		} else {
			glUniformMatrix4fv (location, count, transpose, (GLfloat*)(uintptr_t)_value);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_uniform_matrix4fv) (int location, int count, bool transpose, double _value) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 4 * 4 * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count * 4 * 4]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniformMatrix4fv (location, count, transpose, dataCopy);
			});
		} else {
			glUniformMatrix4fv (location, count, transpose, (GLfloat*)(uintptr_t)_value);
		}

	}


	void lime_gl_uniform_matrix4x2fv (int location, int count, bool transpose, double _value) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 4 * 2 * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count * 4 * 2]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniformMatrix4x2fv (location, count, transpose, dataCopy);
			});
		} else {
			glUniformMatrix4x2fv (location, count, transpose, (GLfloat*)(uintptr_t)_value);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_uniform_matrix4x2fv) (int location, int count, bool transpose, double _value) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 4 * 2 * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count * 4 * 2]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniformMatrix4x2fv (location, count, transpose, dataCopy);
			});
		} else {
			glUniformMatrix4x2fv (location, count, transpose, (GLfloat*)(uintptr_t)_value);
		}
		#endif

	}


	void lime_gl_uniform_matrix4x3fv (int location, int count, bool transpose, double _value) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 4 * 3 * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count * 4 * 3]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniformMatrix4x3fv (location, count, transpose, dataCopy);
			});
		} else {
			glUniformMatrix4x3fv (location, count, transpose, (GLfloat*)(uintptr_t)_value);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_uniform_matrix4x3fv) (int location, int count, bool transpose, double _value) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = count * 4 * 3 * sizeof(GLfloat);
			std::unique_ptr<GLfloat[]> dataCopy (new GLfloat[count * 4 * 3]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)_value, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLfloat* dataCopy) {
				glUniformMatrix4x3fv (location, count, transpose, dataCopy);
			});
		} else {
			glUniformMatrix4x3fv (location, count, transpose, (GLfloat*)(uintptr_t)_value);
		}
		#endif

	}


	bool lime_gl_unmap_buffer (int target) {

		#ifdef LIME_GLES3_API
		return glUnmapBuffer (target);
		#else
		return false;
		#endif

	}


	HL_PRIM bool HL_NAME(hl_gl_unmap_buffer) (int target) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			return OpenGLBindings::renderThread->RunCommandAndWait<bool>(__func__, [=] () {
				return glUnmapBuffer (target);
			});
		} else {
			return glUnmapBuffer (target);
		}
		#else
		return false;
		#endif

	}


	void lime_gl_use_program (int handle) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUseProgram (handle);
			});
		} else {
			glUseProgram (handle);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_use_program) (int handle) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glUseProgram (handle);
			});
		} else {
			glUseProgram (handle);
		}

	}


	void lime_gl_validate_program (int handle) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glValidateProgram (handle);
			});
		} else {
			glValidateProgram (handle);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_validate_program) (int handle) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glValidateProgram (handle);
			});
		} else {
			glValidateProgram (handle);
		}

	}


	void lime_gl_vertex_attrib_divisor (int index, int divisor) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glVertexAttribDivisor (index, divisor);
			});
		} else {
			glVertexAttribDivisor (index, divisor);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_vertex_attrib_divisor) (int index, int divisor) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glVertexAttribDivisor (index, divisor);
			});
		} else {
			glVertexAttribDivisor (index, divisor);
		}
		#endif

	}


	void lime_gl_vertex_attrib_ipointer (int index, int size, int type, int stride, double offset) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glVertexAttribIPointer (index, size, type, stride, (void*)(uintptr_t)offset);
			});
		} else {
			glVertexAttribIPointer (index, size, type, stride, (void*)(uintptr_t)offset);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_vertex_attrib_ipointer) (int index, int size, int type, int stride, double offset) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glVertexAttribIPointer (index, size, type, stride, (void*)(uintptr_t)offset);
			});
		} else {
			glVertexAttribIPointer (index, size, type, stride, (void*)(uintptr_t)offset);
		}
		#endif

	}


	void lime_gl_vertex_attrib_pointer (int index, int size, int type, bool normalized, int stride, double offset) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glVertexAttribPointer (index, size, type, normalized, stride, (void*)(uintptr_t)offset);
			});
		} else {
			glVertexAttribPointer (index, size, type, normalized, stride, (void*)(uintptr_t)offset);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_vertex_attrib_pointer) (int index, int size, int type, bool normalized, int stride, double offset) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glVertexAttribPointer (index, size, type, normalized, stride, (void*)(uintptr_t)offset);
			});
		} else {
			glVertexAttribPointer (index, size, type, normalized, stride, (void*)(uintptr_t)offset);
		}

	}


	void lime_gl_vertex_attribi4i (int index, int v0, int v1, int v2, int v3) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glVertexAttribI4i (index, v0, v1, v2, v3);
			});
		} else {
			glVertexAttribI4i (index, v0, v1, v2, v3);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_vertex_attribi4i) (int index, int v0, int v1, int v2, int v3) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glVertexAttribI4i (index, v0, v1, v2, v3);
			});
		} else {
			glVertexAttribI4i (index, v0, v1, v2, v3);
		}
		#endif

	}


	void lime_gl_vertex_attribi4iv (int index, double v) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = 4 * sizeof(GLint);
			std::unique_ptr<GLint[]> dataCopy (new GLint[4]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)v, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLint* dataCopy) {
				glVertexAttribI4iv (index, dataCopy);
			});
		} else {
			glVertexAttribI4iv (index, (GLint*)(uintptr_t)v);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_vertex_attribi4iv) (int index, double v) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = 4 * sizeof(GLint);
			std::unique_ptr<GLint[]> dataCopy (new GLint[4]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)v, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLint* dataCopy) {
				glVertexAttribI4iv (index, dataCopy);
			});
		} else {
			glVertexAttribI4iv (index, (GLint*)(uintptr_t)v);
		}
		#endif

	}


	void lime_gl_vertex_attribi4ui (int index, int v0, int v1, int v2, int v3) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glVertexAttribI4ui (index, v0, v1, v2, v3);
			});
		} else {
			glVertexAttribI4ui (index, v0, v1, v2, v3);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_vertex_attribi4ui) (int index, int v0, int v1, int v2, int v3) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glVertexAttribI4ui (index, v0, v1, v2, v3);
			});
		} else {
			glVertexAttribI4ui (index, v0, v1, v2, v3);
		}
		#endif

	}


	void lime_gl_vertex_attribi4uiv (int index, double v) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = 4 * sizeof(GLuint);
			std::unique_ptr<GLuint[]> dataCopy (new GLuint[4]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)v, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLuint* dataCopy) {
				glVertexAttribI4uiv (index, dataCopy);
			});
		} else {
			glVertexAttribI4uiv (index, (GLuint*)(uintptr_t)v);
		}
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_vertex_attribi4uiv) (int index, double v) {

		#ifdef LIME_GLES3_API
		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			int dataSize = 4 * sizeof(GLuint);
			std::unique_ptr<GLuint[]> dataCopy (new GLuint[4]);
			memcpy(dataCopy.get (), (void*)(uintptr_t)v, dataSize);
			
			QueueGLBuffer (std::move (dataCopy), [=] (const GLuint* dataCopy) {
				glVertexAttribI4uiv (index, dataCopy);
			});
		} else {
			glVertexAttribI4uiv (index, (GLuint*)(uintptr_t)v);
		}
		#endif

	}


	void lime_gl_vertex_attrib1f (int index, float v0) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glVertexAttrib1f (index, v0);
			});
		} else {
			glVertexAttrib1f (index, v0);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_vertex_attrib1f) (int index, float v0) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glVertexAttrib1f (index, v0);
			});
		} else {
			glVertexAttrib1f (index, v0);
		}

	}


	void lime_gl_vertex_attrib1fv (int index, double v) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::unique_ptr<GLfloat[]> vCopy (new GLfloat[1]);
			memcpy(vCopy.get (), (void*)(uintptr_t)v, 1 * sizeof(GLfloat));
			
			QueueGLBuffer (std::move (vCopy), [=] (const GLfloat* vCopy) {
				glVertexAttrib1fv (index, vCopy);
			});
		} else {
			glVertexAttrib1fv (index, (GLfloat*)(uintptr_t)v);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_vertex_attrib1fv) (int index, double v) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::unique_ptr<GLfloat[]> vCopy (new GLfloat[1]);
			memcpy(vCopy.get (), (void*)(uintptr_t)v, 1 * sizeof(GLfloat));
			
			QueueGLBuffer (std::move (vCopy), [=] (const GLfloat* vCopy) {
				glVertexAttrib1fv (index, vCopy);
			});
		} else {
			glVertexAttrib1fv (index, (GLfloat*)(uintptr_t)v);
		}

	}


	void lime_gl_vertex_attrib2f (int index, float v0, float v1) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glVertexAttrib2f (index, v0, v1);
			});
		} else {
			glVertexAttrib2f (index, v0, v1);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_vertex_attrib2f) (int index, float v0, float v1) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glVertexAttrib2f (index, v0, v1);
			});
		} else {
			glVertexAttrib2f (index, v0, v1);
		}

	}


	void lime_gl_vertex_attrib2fv (int index, double v) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::unique_ptr<GLfloat[]> vCopy (new GLfloat[2]);
			memcpy(vCopy.get (), (void*)(uintptr_t)v, 2 * sizeof(GLfloat));
			
			QueueGLBuffer (std::move (vCopy), [=] (const GLfloat* vCopy) {
				glVertexAttrib2fv (index, vCopy);
			});
		} else {
			glVertexAttrib2fv (index, (GLfloat*)(uintptr_t)v);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_vertex_attrib2fv) (int index, double v) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::unique_ptr<GLfloat[]> vCopy (new GLfloat[2]);
			memcpy(vCopy.get (), (void*)(uintptr_t)v, 2 * sizeof(GLfloat));
			
			QueueGLBuffer (std::move (vCopy), [=] (const GLfloat* vCopy) {
				glVertexAttrib2fv (index, vCopy);
			});
		} else {
			glVertexAttrib2fv (index, (GLfloat*)(uintptr_t)v);
		}

	}


	void lime_gl_vertex_attrib3f (int index, float v0, float v1, float v2) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glVertexAttrib3f (index, v0, v1, v2);
			});
		} else {
			glVertexAttrib3f (index, v0, v1, v2);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_vertex_attrib3f) (int index, float v0, float v1, float v2) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glVertexAttrib3f (index, v0, v1, v2);
			});
		} else {
			glVertexAttrib3f (index, v0, v1, v2);
		}

	}


	void lime_gl_vertex_attrib3fv (int index, double v) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::unique_ptr<GLfloat[]> vCopy (new GLfloat[3]);
			memcpy(vCopy.get (), (void*)(uintptr_t)v, 3 * sizeof(GLfloat));
			
			QueueGLBuffer (std::move (vCopy), [=] (const GLfloat* vCopy) {
				glVertexAttrib3fv (index, vCopy);
			});
		} else {
			glVertexAttrib3fv (index, (GLfloat*)(uintptr_t)v);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_vertex_attrib3fv) (int index, double v) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::unique_ptr<GLfloat[]> vCopy (new GLfloat[3]);
			memcpy(vCopy.get (), (void*)(uintptr_t)v, 3 * sizeof(GLfloat));
			
			QueueGLBuffer (std::move (vCopy), [=] (const GLfloat* vCopy) {
				glVertexAttrib3fv (index, vCopy);
			});
		} else {
			glVertexAttrib3fv (index, (GLfloat*)(uintptr_t)v);
		}

	}


	void lime_gl_vertex_attrib4f (int index, float v0, float v1, float v2, float v3) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glVertexAttrib4f (index, v0, v1, v2, v3);
			});
		} else {
			glVertexAttrib4f (index, v0, v1, v2, v3);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_vertex_attrib4f) (int index, float v0, float v1, float v2, float v3) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glVertexAttrib4f (index, v0, v1, v2, v3);
			});
		} else {
			glVertexAttrib4f (index, v0, v1, v2, v3);
		}

	}


	void lime_gl_vertex_attrib4fv (int index, double v) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::unique_ptr<GLfloat[]> vCopy (new GLfloat[4]);
			memcpy(vCopy.get (), (void*)(uintptr_t)v, 4 * sizeof(GLfloat));
			
			QueueGLBuffer (std::move (vCopy), [=] (const GLfloat* vCopy) {
				glVertexAttrib4fv (index, vCopy);
			});
		} else {
			glVertexAttrib4fv (index, (GLfloat*)(uintptr_t)v);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_vertex_attrib4fv) (int index, double v) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			std::unique_ptr<GLfloat[]> vCopy (new GLfloat[4]);
			memcpy(vCopy.get (), (void*)(uintptr_t)v, 4 * sizeof(GLfloat));
			
			QueueGLBuffer (std::move (vCopy), [=] (const GLfloat* vCopy) {
				glVertexAttrib4fv (index, vCopy);
			});
		} else {
			glVertexAttrib4fv (index, (GLfloat*)(uintptr_t)v);
		}

	}


	void lime_gl_viewport (int x, int y, int width, int height) {

		if (OpenGLBindings::renderThread && OpenGLBindings::isMultiThreaded) {
			if (!OpenGLBindings::renderThread->RecordViewport (x, y, width, height)) return;
			OpenGLBindings::renderThread->PushCommand ([=] () {
				glViewport (x, y, width, height);
			});
		} else {
			glViewport (x, y, width, height);
		}

	}


	HL_PRIM void HL_NAME(hl_gl_viewport) (int x, int y, int width, int height) {

		lime_gl_viewport (x, y, width, height);

	}


	void lime_gl_wait_sync (value sync, int flags, int timeoutA, int timeoutB) {

		#ifdef LIME_GLES3_API
		GLuint64 timeout = (GLuint64) timeoutA << 32 | timeoutB;
		glWaitSync ((GLsync)val_data (sync), flags, timeout);
		#endif

	}


	HL_PRIM void HL_NAME(hl_gl_wait_sync) (HL_CFFIPointer* sync, int flags, int timeoutA, int timeoutB) {

		#ifdef LIME_GLES3_API
		GLuint64 timeout = (GLuint64) timeoutA << 32 | timeoutB;
		glWaitSync ((GLsync)sync->ptr, flags, timeout);
		#endif

	}


	bool OpenGLBindings::Init () {

		static bool result = true;

		if (!initialized) {

			initialized = true;

			#ifdef HX_LINUX

			OpenGLBindings::handle = dlopen ("libGL.so.1", RTLD_NOW|RTLD_GLOBAL);

			if (!OpenGLBindings::handle) {

				OpenGLBindings::handle = dlopen ("libGL.so", RTLD_NOW|RTLD_GLOBAL);

			}

			if (!OpenGLBindings::handle) {

				result = false;
				return result;

			}

			#endif

			#ifdef NATIVE_TOOLKIT_SDL_ANGLE

			#ifdef HX_WINRT
			return true;
			#else
			OpenGLBindings::eglHandle = LoadLibraryW (L"libegl.dll");

			if (!OpenGLBindings::eglHandle) {

				result = false;
				return result;

			}
			#endif

			#endif

			#ifdef NEED_EXTENSIONS
			#define GET_EXTENSION
			#include "OpenGLExtensions.h"
			#undef DEFINE_EXTENSION
			#endif

		}

		return result;

	}


	DEFINE_PRIME1v (lime_gl_active_texture);
	DEFINE_PRIME2v (lime_gl_attach_shader);
	DEFINE_PRIME2v (lime_gl_begin_query);
	DEFINE_PRIME1v (lime_gl_begin_transform_feedback);
	DEFINE_PRIME3v (lime_gl_bind_attrib_location);
	DEFINE_PRIME2v (lime_gl_bind_buffer);
	DEFINE_PRIME3v (lime_gl_bind_buffer_base);
	DEFINE_PRIME5v (lime_gl_bind_buffer_range);
	DEFINE_PRIME2v (lime_gl_bind_framebuffer);
	DEFINE_PRIME2v (lime_gl_bind_renderbuffer);
	DEFINE_PRIME2v (lime_gl_bind_sampler);
	DEFINE_PRIME2v (lime_gl_bind_texture);
	DEFINE_PRIME2v (lime_gl_bind_transform_feedback);
	DEFINE_PRIME1v (lime_gl_bind_vertex_array);
	DEFINE_PRIME4v (lime_gl_blend_color);
	DEFINE_PRIME1v (lime_gl_blend_equation);
	DEFINE_PRIME2v (lime_gl_blend_equation_separate);
	DEFINE_PRIME2v (lime_gl_blend_func);
	DEFINE_PRIME4v (lime_gl_blend_func_separate);
	DEFINE_PRIME10v (lime_gl_blit_framebuffer);
	DEFINE_PRIME3 (lime_gl_queue_quad_buffer);
	DEFINE_PRIME4 (lime_gl_queue_triangle_buffer);
	DEFINE_PRIME3 (lime_gl_queue_tile_buffer);
	DEFINE_PRIME3 (lime_gl_queue_uniform_matrix);
	DEFINE_PRIME3 (lime_gl_queue_projection_matrix);
	DEFINE_PRIME0 (lime_gl_shader_attribute_repetition);
	DEFINE_PRIME4 (lime_gl_snapshot_shader_params);
	DEFINE_PRIME4 (lime_gl_recapture_shader_params);
	DEFINE_PRIME2 (lime_gl_queue_shader_params);
	DEFINE_PRIME4 (lime_gl_materialize_shader_params);
	DEFINE_PRIME4v (lime_gl_buffer_data);
	DEFINE_PRIME4v (lime_gl_buffer_sub_data);
	DEFINE_PRIME1 (lime_gl_check_framebuffer_status);
	DEFINE_PRIME1v (lime_gl_clear);
	DEFINE_PRIME4v (lime_gl_clear_bufferfi);
	DEFINE_PRIME3v (lime_gl_clear_bufferfv);
	DEFINE_PRIME3v (lime_gl_clear_bufferiv);
	DEFINE_PRIME3v (lime_gl_clear_bufferuiv);
	DEFINE_PRIME4v (lime_gl_clear_color);
	DEFINE_PRIME1v (lime_gl_clear_depthf);
	DEFINE_PRIME1v (lime_gl_clear_stencil);
	DEFINE_PRIME4 (lime_gl_client_wait_sync);
	DEFINE_PRIME4v (lime_gl_color_mask);
	DEFINE_PRIME1v (lime_gl_compile_shader);
	DEFINE_PRIME8v (lime_gl_compressed_tex_image_2d);
	DEFINE_PRIME9v (lime_gl_compressed_tex_image_3d);
	DEFINE_PRIME9v (lime_gl_compressed_tex_sub_image_2d);
	DEFINE_PRIME11v (lime_gl_compressed_tex_sub_image_3d);
	DEFINE_PRIME5v (lime_gl_copy_buffer_sub_data);
	DEFINE_PRIME8v (lime_gl_copy_tex_image_2d);
	DEFINE_PRIME8v (lime_gl_copy_tex_sub_image_2d);
	DEFINE_PRIME9v (lime_gl_copy_tex_sub_image_3d);
	DEFINE_PRIME0 (lime_gl_create_buffer);
	DEFINE_PRIME0 (lime_gl_create_framebuffer);
	DEFINE_PRIME0 (lime_gl_create_program);
	DEFINE_PRIME0 (lime_gl_create_query);
	DEFINE_PRIME0 (lime_gl_create_renderbuffer);
	DEFINE_PRIME0 (lime_gl_create_sampler);
	DEFINE_PRIME1 (lime_gl_create_shader);
	DEFINE_PRIME0 (lime_gl_create_texture);
	DEFINE_PRIME0 (lime_gl_create_transform_feedback);
	DEFINE_PRIME0 (lime_gl_create_vertex_array);
	DEFINE_PRIME1v (lime_gl_cull_face);
	DEFINE_PRIME1v (lime_gl_delete_buffer);
	DEFINE_PRIME1v (lime_gl_delete_framebuffer);
	DEFINE_PRIME1v (lime_gl_delete_program);
	DEFINE_PRIME1v (lime_gl_delete_query);
	DEFINE_PRIME1v (lime_gl_delete_renderbuffer);
	DEFINE_PRIME1v (lime_gl_delete_sampler);
	DEFINE_PRIME1v (lime_gl_delete_shader);
	DEFINE_PRIME1v (lime_gl_delete_sync);
	DEFINE_PRIME1v (lime_gl_delete_texture);
	DEFINE_PRIME1v (lime_gl_delete_transform_feedback);
	DEFINE_PRIME1v (lime_gl_delete_vertex_array);
	DEFINE_PRIME1v (lime_gl_depth_func);
	DEFINE_PRIME1v (lime_gl_depth_mask);
	DEFINE_PRIME2v (lime_gl_depth_rangef);
	DEFINE_PRIME2v (lime_gl_detach_shader);
	DEFINE_PRIME1v (lime_gl_disable);
	DEFINE_PRIME1v (lime_gl_disable_vertex_attrib_array);
	DEFINE_PRIME3v (lime_gl_draw_arrays);
	DEFINE_PRIME4v (lime_gl_draw_arrays_instanced);
	DEFINE_PRIME1v (lime_gl_draw_buffers);
	DEFINE_PRIME4v (lime_gl_draw_elements);
	DEFINE_PRIME5v (lime_gl_draw_elements_instanced);
	DEFINE_PRIME6v (lime_gl_draw_range_elements);
	DEFINE_PRIME1v (lime_gl_enable);
	DEFINE_PRIME1v (lime_gl_enable_vertex_attrib_array);
	DEFINE_PRIME1v (lime_gl_end_query);
	DEFINE_PRIME0v (lime_gl_end_transform_feedback);
	DEFINE_PRIME2 (lime_gl_fence_sync);
	DEFINE_PRIME0v (lime_gl_finish);
	DEFINE_PRIME0v (lime_gl_flush);
	DEFINE_PRIME4v (lime_gl_framebuffer_renderbuffer);
	DEFINE_PRIME5v (lime_gl_framebuffer_texture_layer);
	DEFINE_PRIME5v (lime_gl_framebuffer_texture2D);
	DEFINE_PRIME1v (lime_gl_front_face);
	DEFINE_PRIME1v (lime_gl_generate_mipmap);
	DEFINE_PRIME2 (lime_gl_get_active_attrib);
	DEFINE_PRIME2 (lime_gl_get_active_uniform);
	DEFINE_PRIME3 (lime_gl_get_active_uniform_blocki);
	DEFINE_PRIME4v (lime_gl_get_active_uniform_blockiv);
	DEFINE_PRIME2 (lime_gl_get_active_uniform_block_name);
	DEFINE_PRIME4v (lime_gl_get_active_uniformsiv);
	DEFINE_PRIME1 (lime_gl_get_attached_shaders);
	DEFINE_PRIME2 (lime_gl_get_attrib_location);
	DEFINE_PRIME1 (lime_gl_get_boolean);
	DEFINE_PRIME2v (lime_gl_get_booleanv);
	DEFINE_PRIME2 (lime_gl_get_buffer_parameteri);
	DEFINE_PRIME3v (lime_gl_get_buffer_parameteriv);
	DEFINE_PRIME3v (lime_gl_get_buffer_parameteri64v);
	DEFINE_PRIME2 (lime_gl_get_buffer_pointerv);
	DEFINE_PRIME4v (lime_gl_get_buffer_sub_data);
	DEFINE_PRIME0 (lime_gl_get_context_attributes);
	DEFINE_PRIME0 (lime_gl_get_error);
	DEFINE_PRIME1 (lime_gl_get_extension);
	DEFINE_PRIME1 (lime_gl_get_float);
	DEFINE_PRIME2v (lime_gl_get_floatv);
	DEFINE_PRIME2 (lime_gl_get_frag_data_location);
	DEFINE_PRIME3 (lime_gl_get_framebuffer_attachment_parameteri);
	DEFINE_PRIME4v (lime_gl_get_framebuffer_attachment_parameteriv);
	DEFINE_PRIME1 (lime_gl_get_integer);
	DEFINE_PRIME2v (lime_gl_get_integerv);
	DEFINE_PRIME2v (lime_gl_get_integer64v);
	DEFINE_PRIME3v (lime_gl_get_integer64i_v);
	DEFINE_PRIME3v (lime_gl_get_integeri_v);
	DEFINE_PRIME5v (lime_gl_get_internalformativ);
	DEFINE_PRIME2 (lime_gl_get_programi);
	DEFINE_PRIME3v (lime_gl_get_programiv);
	DEFINE_PRIME3v (lime_gl_get_program_binary);
	DEFINE_PRIME1 (lime_gl_get_program_info_log);
	DEFINE_PRIME2 (lime_gl_get_queryi);
	DEFINE_PRIME3v (lime_gl_get_queryiv);
	DEFINE_PRIME2 (lime_gl_get_query_objectui);
	DEFINE_PRIME3v (lime_gl_get_query_objectuiv);
	DEFINE_PRIME2 (lime_gl_get_renderbuffer_parameteri);
	DEFINE_PRIME3v (lime_gl_get_renderbuffer_parameteriv);
	DEFINE_PRIME2 (lime_gl_get_sampler_parameterf);
	DEFINE_PRIME3v (lime_gl_get_sampler_parameterfv);
	DEFINE_PRIME2 (lime_gl_get_sampler_parameteri);
	DEFINE_PRIME3v (lime_gl_get_sampler_parameteriv);
	DEFINE_PRIME1 (lime_gl_get_shader_info_log);
	DEFINE_PRIME2 (lime_gl_get_shaderi);
	DEFINE_PRIME3v (lime_gl_get_shaderiv);
	DEFINE_PRIME2 (lime_gl_get_shader_precision_format);
	DEFINE_PRIME1 (lime_gl_get_shader_source);
	DEFINE_PRIME1 (lime_gl_get_string);
	DEFINE_PRIME2 (lime_gl_get_stringi);
	DEFINE_PRIME2 (lime_gl_get_sync_parameteri);
	DEFINE_PRIME3v (lime_gl_get_sync_parameteriv);
	DEFINE_PRIME2 (lime_gl_get_tex_parameterf);
	DEFINE_PRIME3v (lime_gl_get_tex_parameterfv);
	DEFINE_PRIME3 (lime_gl_get_tex_level_parameteri);
	DEFINE_PRIME2 (lime_gl_get_tex_parameteri);
	DEFINE_PRIME3v (lime_gl_get_tex_parameteriv);
	DEFINE_PRIME2 (lime_gl_get_transform_feedback_varying);
	DEFINE_PRIME2 (lime_gl_get_uniformf);
	DEFINE_PRIME3v (lime_gl_get_uniformfv);
	DEFINE_PRIME2 (lime_gl_get_uniformi);
	DEFINE_PRIME3v (lime_gl_get_uniformiv);
	DEFINE_PRIME2 (lime_gl_get_uniformui);
	DEFINE_PRIME3v (lime_gl_get_uniformuiv);
	DEFINE_PRIME2 (lime_gl_get_uniform_block_index);
	DEFINE_PRIME3 (lime_gl_get_shader_binding_locations);
	DEFINE_PRIME2 (lime_gl_get_uniform_location);
	DEFINE_PRIME2 (lime_gl_get_vertex_attribf);
	DEFINE_PRIME3v (lime_gl_get_vertex_attribfv);
	DEFINE_PRIME2 (lime_gl_get_vertex_attribi);
	DEFINE_PRIME3v (lime_gl_get_vertex_attribiv);
	DEFINE_PRIME2 (lime_gl_get_vertex_attribii);
	DEFINE_PRIME3v (lime_gl_get_vertex_attribiiv);
	DEFINE_PRIME2 (lime_gl_get_vertex_attribiui);
	DEFINE_PRIME3v (lime_gl_get_vertex_attribiuiv);
	DEFINE_PRIME2 (lime_gl_get_vertex_attrib_pointerv);
	DEFINE_PRIME2v (lime_gl_hint);
	DEFINE_PRIME2v (lime_gl_invalidate_framebuffer);
	DEFINE_PRIME6v (lime_gl_invalidate_sub_framebuffer);
	DEFINE_PRIME1 (lime_gl_is_buffer);
	DEFINE_PRIME1 (lime_gl_is_enabled);
	DEFINE_PRIME1 (lime_gl_is_framebuffer);
	DEFINE_PRIME1 (lime_gl_is_program);
	DEFINE_PRIME1 (lime_gl_is_query);
	DEFINE_PRIME1 (lime_gl_is_renderbuffer);
	DEFINE_PRIME1 (lime_gl_is_sampler);
	DEFINE_PRIME1 (lime_gl_is_shader);
	DEFINE_PRIME1 (lime_gl_is_sync);
	DEFINE_PRIME1 (lime_gl_is_texture);
	DEFINE_PRIME1 (lime_gl_is_transform_feedback);
	DEFINE_PRIME1 (lime_gl_is_vertex_array);
	DEFINE_PRIME1v (lime_gl_line_width);
	DEFINE_PRIME1v (lime_gl_link_program);
	DEFINE_PRIME4 (lime_gl_map_buffer_range);
	DEFINE_PRIME1v (lime_gl_object_deregister);
	DEFINE_PRIME2 (lime_gl_object_from_id);
	DEFINE_PRIME3 (lime_gl_object_register);
	DEFINE_PRIME0v (lime_gl_pause_transform_feedback);
	DEFINE_PRIME2v (lime_gl_pixel_storei);
	DEFINE_PRIME2v (lime_gl_polygon_offset);
	DEFINE_PRIME4v (lime_gl_program_binary);
	DEFINE_PRIME3v (lime_gl_program_parameteri);
	DEFINE_PRIME1v (lime_gl_read_buffer);
	DEFINE_PRIME7v (lime_gl_read_pixels);
	DEFINE_PRIME0v (lime_gl_release_shader_compiler);
	DEFINE_PRIME4v (lime_gl_renderbuffer_storage);
	DEFINE_PRIME5v (lime_gl_renderbuffer_storage_multisample);
	DEFINE_PRIME0v (lime_gl_resume_transform_feedback);
	DEFINE_PRIME2v (lime_gl_sample_coverage);
	DEFINE_PRIME3v (lime_gl_sampler_parameterf);
	DEFINE_PRIME3v (lime_gl_sampler_parameteri);
	DEFINE_PRIME4v (lime_gl_scissor);
	DEFINE_PRIME4v (lime_gl_shader_binary);
	DEFINE_PRIME2v (lime_gl_shader_source);
	DEFINE_PRIME3v (lime_gl_stencil_func);
	DEFINE_PRIME4v (lime_gl_stencil_func_separate);
	DEFINE_PRIME1v (lime_gl_stencil_mask);
	DEFINE_PRIME2v (lime_gl_stencil_mask_separate);
	DEFINE_PRIME3v (lime_gl_stencil_op);
	DEFINE_PRIME4v (lime_gl_stencil_op_separate);
	DEFINE_PRIME7 (lime_gl_queue_packed_texture_image_2d);
	DEFINE_PRIME9v (lime_gl_tex_image_2d);
	DEFINE_PRIME10v (lime_gl_tex_image_3d);
	DEFINE_PRIME3v (lime_gl_tex_parameterf);
	DEFINE_PRIME3v (lime_gl_tex_parameteri);
	DEFINE_PRIME5v (lime_gl_tex_storage_2d);
	DEFINE_PRIME6v (lime_gl_tex_storage_3d);
	DEFINE_PRIME9v (lime_gl_tex_sub_image_2d);
	DEFINE_PRIME11v (lime_gl_tex_sub_image_3d);
	DEFINE_PRIME3v (lime_gl_transform_feedback_varyings);
	DEFINE_PRIME2v (lime_gl_uniform1f);
	DEFINE_PRIME3v (lime_gl_uniform1fv);
	DEFINE_PRIME2v (lime_gl_uniform1i);
	DEFINE_PRIME3v (lime_gl_uniform1iv);
	DEFINE_PRIME2v (lime_gl_uniform1ui);
	DEFINE_PRIME3v (lime_gl_uniform1uiv);
	DEFINE_PRIME3v (lime_gl_uniform2f);
	DEFINE_PRIME3v (lime_gl_uniform2fv);
	DEFINE_PRIME3v (lime_gl_uniform2i);
	DEFINE_PRIME3v (lime_gl_uniform2iv);
	DEFINE_PRIME3v (lime_gl_uniform2ui);
	DEFINE_PRIME3v (lime_gl_uniform2uiv);
	DEFINE_PRIME4v (lime_gl_uniform3f);
	DEFINE_PRIME3v (lime_gl_uniform3fv);
	DEFINE_PRIME4v (lime_gl_uniform3i);
	DEFINE_PRIME3v (lime_gl_uniform3iv);
	DEFINE_PRIME4v (lime_gl_uniform3ui);
	DEFINE_PRIME3v (lime_gl_uniform3uiv);
	DEFINE_PRIME5v (lime_gl_uniform4f);
	DEFINE_PRIME3v (lime_gl_uniform4fv);
	DEFINE_PRIME5v (lime_gl_uniform4i);
	DEFINE_PRIME3v (lime_gl_uniform4iv);
	DEFINE_PRIME5v (lime_gl_uniform4ui);
	DEFINE_PRIME3v (lime_gl_uniform4uiv);
	DEFINE_PRIME3v (lime_gl_uniform_block_binding);
	DEFINE_PRIME4v (lime_gl_uniform_matrix2fv);
	DEFINE_PRIME4v (lime_gl_uniform_matrix2x3fv);
	DEFINE_PRIME4v (lime_gl_uniform_matrix2x4fv);
	DEFINE_PRIME4v (lime_gl_uniform_matrix3fv);
	DEFINE_PRIME4v (lime_gl_uniform_matrix3x2fv);
	DEFINE_PRIME4v (lime_gl_uniform_matrix3x4fv);
	DEFINE_PRIME4v (lime_gl_uniform_matrix4fv);
	DEFINE_PRIME4v (lime_gl_uniform_matrix4x2fv);
	DEFINE_PRIME4v (lime_gl_uniform_matrix4x3fv);
	DEFINE_PRIME1 (lime_gl_unmap_buffer);
	DEFINE_PRIME1v (lime_gl_use_program);
	DEFINE_PRIME1v (lime_gl_validate_program);
	DEFINE_PRIME2v (lime_gl_vertex_attrib_divisor);
	DEFINE_PRIME5v (lime_gl_vertex_attrib_ipointer);
	DEFINE_PRIME6v (lime_gl_vertex_attrib_pointer);
	DEFINE_PRIME5v (lime_gl_vertex_attribi4i);
	DEFINE_PRIME2v (lime_gl_vertex_attribi4iv);
	DEFINE_PRIME5v (lime_gl_vertex_attribi4ui);
	DEFINE_PRIME2v (lime_gl_vertex_attribi4uiv);
	DEFINE_PRIME2v (lime_gl_vertex_attrib1f);
	DEFINE_PRIME2v (lime_gl_vertex_attrib1fv);
	DEFINE_PRIME3v (lime_gl_vertex_attrib2f);
	DEFINE_PRIME2v (lime_gl_vertex_attrib2fv);
	DEFINE_PRIME4v (lime_gl_vertex_attrib3f);
	DEFINE_PRIME2v (lime_gl_vertex_attrib3fv);
	DEFINE_PRIME5v (lime_gl_vertex_attrib4f);
	DEFINE_PRIME2v (lime_gl_vertex_attrib4fv);
	DEFINE_PRIME4v (lime_gl_viewport);
	DEFINE_PRIME4v (lime_gl_wait_sync);


	#define _TBYTES _OBJ (_I32 _BYTES)
	#define _TCFFIPOINTER _DYN

	#define _TGLOBJECT _OBJ (_I32 _TCFFIPOINTER _OBJ (_I32 _ARR))


	DEFINE_HL_PRIM (_VOID, hl_gl_active_texture, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_attach_shader, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_begin_query, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_begin_transform_feedback, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_bind_attrib_location, _I32 _I32 _STRING);
	DEFINE_HL_PRIM (_VOID, hl_gl_bind_buffer, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_bind_buffer_base, _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_bind_buffer_range, _I32 _I32 _I32 _F64 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_bind_framebuffer, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_bind_renderbuffer, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_bind_sampler, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_bind_texture, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_bind_transform_feedback, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_bind_vertex_array, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_blend_color, _F32 _F32 _F32 _F32);
	DEFINE_HL_PRIM (_VOID, hl_gl_blend_equation, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_blend_equation_separate, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_blend_func, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_blend_func_separate, _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_blit_framebuffer, _I32 _I32 _I32 _I32 _I32 _I32 _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_buffer_data, _I32 _I32 _F64 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_buffer_sub_data, _I32 _I32 _I32 _F64);
	DEFINE_HL_PRIM (_I32, hl_gl_check_framebuffer_status, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_clear, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_clear_bufferfi, _I32 _I32 _F32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_clear_bufferfv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_clear_bufferiv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_clear_bufferuiv,  _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_clear_color, _F32 _F32 _F32 _F32);
	DEFINE_HL_PRIM (_VOID, hl_gl_clear_depthf, _F32);
	DEFINE_HL_PRIM (_VOID, hl_gl_clear_stencil, _I32);
	DEFINE_HL_PRIM (_I32, hl_gl_client_wait_sync, _TCFFIPOINTER _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_color_mask, _BOOL _BOOL _BOOL _BOOL);
	DEFINE_HL_PRIM (_VOID, hl_gl_compile_shader, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_compressed_tex_image_2d, _I32 _I32 _I32 _I32 _I32 _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_compressed_tex_image_3d, _I32 _I32 _I32 _I32 _I32 _I32 _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_compressed_tex_sub_image_2d, _I32 _I32 _I32 _I32 _I32 _I32 _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_compressed_tex_sub_image_3d, _I32 _I32 _I32 _I32 _I32 _I32 _I32 _I32 _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_copy_buffer_sub_data, _I32 _I32 _F64 _F64 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_copy_tex_image_2d, _I32 _I32 _I32 _I32 _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_copy_tex_sub_image_2d, _I32 _I32 _I32 _I32 _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_copy_tex_sub_image_3d, _I32 _I32 _I32 _I32 _I32 _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_I32, hl_gl_create_buffer, _NO_ARG);
	DEFINE_HL_PRIM (_I32, hl_gl_create_framebuffer, _NO_ARG);
	DEFINE_HL_PRIM (_I32, hl_gl_create_program, _NO_ARG);
	DEFINE_HL_PRIM (_I32, hl_gl_create_query, _NO_ARG);
	DEFINE_HL_PRIM (_I32, hl_gl_create_renderbuffer, _NO_ARG);
	DEFINE_HL_PRIM (_I32, hl_gl_create_sampler, _NO_ARG);
	DEFINE_HL_PRIM (_I32, hl_gl_create_shader, _I32);
	DEFINE_HL_PRIM (_I32, hl_gl_create_texture, _NO_ARG);
	DEFINE_HL_PRIM (_I32, hl_gl_create_transform_feedback, _NO_ARG);
	DEFINE_HL_PRIM (_I32, hl_gl_create_vertex_array, _NO_ARG);
	DEFINE_HL_PRIM (_VOID, hl_gl_cull_face, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_delete_buffer, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_delete_framebuffer, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_delete_program, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_delete_query, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_delete_renderbuffer, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_delete_sampler, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_delete_shader, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_delete_sync, _TCFFIPOINTER);
	DEFINE_HL_PRIM (_VOID, hl_gl_delete_texture, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_delete_transform_feedback, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_delete_vertex_array, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_depth_func, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_depth_mask, _BOOL);
	DEFINE_HL_PRIM (_VOID, hl_gl_depth_rangef, _F32 _F32);
	DEFINE_HL_PRIM (_VOID, hl_gl_detach_shader, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_disable, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_disable_vertex_attrib_array, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_draw_arrays, _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_draw_arrays_instanced, _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_draw_buffers, _ARR);
	DEFINE_HL_PRIM (_VOID, hl_gl_draw_elements, _I32 _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_draw_elements_instanced, _I32 _I32 _I32 _F64 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_draw_range_elements, _I32 _I32 _I32 _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_enable, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_enable_vertex_attrib_array, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_end_query, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_end_transform_feedback, _NO_ARG);
	DEFINE_HL_PRIM (_TCFFIPOINTER, hl_gl_fence_sync, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_finish, _NO_ARG);
	DEFINE_HL_PRIM (_VOID, hl_gl_flush, _NO_ARG);
	DEFINE_HL_PRIM (_VOID, hl_gl_framebuffer_renderbuffer, _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_framebuffer_texture_layer, _I32 _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_framebuffer_texture2D, _I32 _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_front_face, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_generate_mipmap, _I32);
	DEFINE_HL_PRIM (_DYN, hl_gl_get_active_attrib, _I32 _I32);
	DEFINE_HL_PRIM (_DYN, hl_gl_get_active_uniform, _I32 _I32);
	DEFINE_HL_PRIM (_I32, hl_gl_get_active_uniform_blocki, _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_active_uniform_blockiv, _I32 _I32 _I32 _F64);
	DEFINE_HL_PRIM (_BYTES, hl_gl_get_active_uniform_block_name, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_active_uniformsiv, _I32 _ARR _I32 _F64);
	DEFINE_HL_PRIM (_ARR, hl_gl_get_attached_shaders, _I32);
	DEFINE_HL_PRIM (_I32, hl_gl_get_attrib_location, _I32 _STRING);
	DEFINE_HL_PRIM (_BOOL, hl_gl_get_boolean, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_booleanv, _I32 _F64);
	DEFINE_HL_PRIM (_I32, hl_gl_get_buffer_parameteri, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_buffer_parameteriv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_buffer_parameteri64v, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_F64, hl_gl_get_buffer_pointerv, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_buffer_sub_data, _I32 _F64 _I32 _F64);
	DEFINE_HL_PRIM (_DYN, hl_gl_get_context_attributes, _NO_ARG);
	DEFINE_HL_PRIM (_I32, hl_gl_get_error, _NO_ARG);
	DEFINE_HL_PRIM (_DYN, hl_gl_get_extension, _STRING);
	DEFINE_HL_PRIM (_F32, hl_gl_get_float, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_floatv, _I32 _F64);
	DEFINE_HL_PRIM (_I32, hl_gl_get_frag_data_location, _I32 _STRING);
	DEFINE_HL_PRIM (_I32, hl_gl_get_framebuffer_attachment_parameteri, _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_framebuffer_attachment_parameteriv, _I32 _I32 _I32 _F64);
	DEFINE_HL_PRIM (_I32, hl_gl_get_integer, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_integerv, _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_integer64v, _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_integer64i_v, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_integeri_v, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_internalformativ, _I32 _I32 _I32 _I32 _F64);
	DEFINE_HL_PRIM (_I32, hl_gl_get_programi, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_programiv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_program_binary, _I32 _I32 _TBYTES);
	DEFINE_HL_PRIM (_BYTES, hl_gl_get_program_info_log, _I32);
	DEFINE_HL_PRIM (_I32, hl_gl_get_queryi, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_queryiv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_I32, hl_gl_get_query_objectui, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_query_objectuiv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_I32, hl_gl_get_renderbuffer_parameteri, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_renderbuffer_parameteriv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_F32, hl_gl_get_sampler_parameterf, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_sampler_parameterfv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_I32, hl_gl_get_sampler_parameteri, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_sampler_parameteriv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_BYTES, hl_gl_get_shader_info_log, _I32);
	DEFINE_HL_PRIM (_I32, hl_gl_get_shaderi, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_shaderiv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_DYN, hl_gl_get_shader_precision_format, _I32 _I32);
	DEFINE_HL_PRIM (_BYTES, hl_gl_get_shader_source, _I32);
	DEFINE_HL_PRIM (_BYTES, hl_gl_get_string, _I32);
	DEFINE_HL_PRIM (_BYTES, hl_gl_get_stringi, _I32 _I32);
	DEFINE_HL_PRIM (_I32, hl_gl_get_sync_parameteri, _TCFFIPOINTER _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_sync_parameteriv, _TCFFIPOINTER _I32 _F64);
	DEFINE_HL_PRIM (_F32, hl_gl_get_tex_parameterf, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_tex_parameterfv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_I32, hl_gl_get_tex_parameteri, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_tex_parameteriv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_DYN, hl_gl_get_transform_feedback_varying, _I32 _I32);
	DEFINE_HL_PRIM (_F32, hl_gl_get_uniformf, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_uniformfv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_I32, hl_gl_get_uniformi, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_uniformiv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_I32, hl_gl_get_uniformui, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_uniformuiv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_I32, hl_gl_get_uniform_block_index, _I32 _STRING);
	DEFINE_HL_PRIM (_I32, hl_gl_get_uniform_location, _I32 _STRING);
	DEFINE_HL_PRIM (_F32, hl_gl_get_vertex_attribf, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_vertex_attribfv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_I32, hl_gl_get_vertex_attribi, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_vertex_attribiv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_I32, hl_gl_get_vertex_attribii, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_vertex_attribiiv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_I32, hl_gl_get_vertex_attribiui, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_get_vertex_attribiuiv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_F64, hl_gl_get_vertex_attrib_pointerv, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_hint, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_invalidate_framebuffer, _I32 _ARR);
	DEFINE_HL_PRIM (_VOID, hl_gl_invalidate_sub_framebuffer, _I32 _ARR _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_BOOL, hl_gl_is_buffer, _I32);
	DEFINE_HL_PRIM (_BOOL, hl_gl_is_enabled, _I32);
	DEFINE_HL_PRIM (_BOOL, hl_gl_is_framebuffer, _I32);
	DEFINE_HL_PRIM (_BOOL, hl_gl_is_program, _I32);
	DEFINE_HL_PRIM (_BOOL, hl_gl_is_query, _I32);
	DEFINE_HL_PRIM (_BOOL, hl_gl_is_renderbuffer, _I32);
	DEFINE_HL_PRIM (_BOOL, hl_gl_is_sampler, _I32);
	DEFINE_HL_PRIM (_BOOL, hl_gl_is_shader, _I32);
	DEFINE_HL_PRIM (_BOOL, hl_gl_is_sync, _TCFFIPOINTER);
	DEFINE_HL_PRIM (_BOOL, hl_gl_is_texture, _I32);
	DEFINE_HL_PRIM (_BOOL, hl_gl_is_transform_feedback, _I32);
	DEFINE_HL_PRIM (_BOOL, hl_gl_is_vertex_array, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_line_width, _F32);
	DEFINE_HL_PRIM (_VOID, hl_gl_link_program, _I32);
	DEFINE_HL_PRIM (_F64, hl_gl_map_buffer_range, _I32 _F64 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_object_deregister, _TGLOBJECT);
	DEFINE_HL_PRIM (_TGLOBJECT, hl_gl_object_from_id, _I32 _I32);
	DEFINE_HL_PRIM (_TCFFIPOINTER, hl_gl_object_register, _I32 _I32 _TGLOBJECT);
	DEFINE_HL_PRIM (_VOID, hl_gl_pause_transform_feedback, _NO_ARG);
	DEFINE_HL_PRIM (_VOID, hl_gl_pixel_storei, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_polygon_offset, _F32 _F32);
	DEFINE_HL_PRIM (_VOID, hl_gl_program_binary, _I32 _I32 _F64 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_program_parameteri, _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_read_buffer, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_read_pixels, _I32 _I32 _I32 _I32 _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_release_shader_compiler, _NO_ARG);
	DEFINE_HL_PRIM (_VOID, hl_gl_renderbuffer_storage, _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_renderbuffer_storage_multisample, _I32 _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_resume_transform_feedback, _NO_ARG);
	DEFINE_HL_PRIM (_VOID, hl_gl_sample_coverage, _F32 _BOOL);
	DEFINE_HL_PRIM (_VOID, hl_gl_sampler_parameterf, _I32 _I32 _F32);
	DEFINE_HL_PRIM (_VOID, hl_gl_sampler_parameteri, _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_scissor, _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_shader_binary, _ARR _I32 _F64 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_shader_source, _I32 _STRING);
	DEFINE_HL_PRIM (_VOID, hl_gl_stencil_func, _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_stencil_func_separate, _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_stencil_mask, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_stencil_mask_separate, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_stencil_op, _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_stencil_op_separate, _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_tex_image_2d, _I32 _I32 _I32 _I32 _I32 _I32 _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_tex_image_3d, _I32 _I32 _I32 _I32 _I32 _I32 _I32 _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_tex_parameterf, _I32 _I32 _F32);
	DEFINE_HL_PRIM (_VOID, hl_gl_tex_parameteri, _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_tex_storage_2d, _I32 _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_tex_storage_3d, _I32 _I32 _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_tex_sub_image_2d, _I32 _I32 _I32 _I32 _I32 _I32 _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_tex_sub_image_3d, _I32 _I32 _I32 _I32 _I32 _I32 _I32 _I32 _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_transform_feedback_varyings, _I32 _ARR _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform1f, _I32 _F32);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform1fv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform1i, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform1iv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform1ui, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform1uiv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform2f, _I32 _F32 _F32);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform2fv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform2i, _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform2iv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform2ui, _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform2uiv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform3f, _I32 _F32 _F32 _F32);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform3fv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform3i, _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform3iv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform3ui, _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform3uiv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform4f, _I32 _F32 _F32 _F32 _F32);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform4fv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform4i, _I32 _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform4iv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform4ui, _I32 _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform4uiv, _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform_block_binding, _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform_matrix2fv, _I32 _I32 _BOOL _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform_matrix2x3fv, _I32 _I32 _BOOL _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform_matrix2x4fv, _I32 _I32 _BOOL _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform_matrix3fv, _I32 _I32 _BOOL _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform_matrix3x2fv, _I32 _I32 _BOOL _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform_matrix3x4fv, _I32 _I32 _BOOL _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform_matrix4fv, _I32 _I32 _BOOL _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform_matrix4x2fv, _I32 _I32 _BOOL _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_uniform_matrix4x3fv, _I32 _I32 _BOOL _F64);
	DEFINE_HL_PRIM (_BOOL, hl_gl_unmap_buffer, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_use_program, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_validate_program, _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_vertex_attrib_divisor, _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_vertex_attrib_ipointer, _I32 _I32 _I32 _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_vertex_attrib_pointer, _I32 _I32 _I32 _BOOL _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_vertex_attribi4i, _I32 _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_vertex_attribi4iv, _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_vertex_attribi4ui, _I32 _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_vertex_attribi4uiv, _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_vertex_attrib1f, _I32 _F32);
	DEFINE_HL_PRIM (_VOID, hl_gl_vertex_attrib1fv, _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_vertex_attrib2f, _I32 _F32 _F32);
	DEFINE_HL_PRIM (_VOID, hl_gl_vertex_attrib2fv, _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_vertex_attrib3f, _I32 _F32 _F32 _F32);
	DEFINE_HL_PRIM (_VOID, hl_gl_vertex_attrib3fv, _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_vertex_attrib4f, _I32 _F32 _F32 _F32 _F32);
	DEFINE_HL_PRIM (_VOID, hl_gl_vertex_attrib4fv, _I32 _F64);
	DEFINE_HL_PRIM (_VOID, hl_gl_viewport, _I32 _I32 _I32 _I32);
	DEFINE_HL_PRIM (_VOID, hl_gl_wait_sync, _TCFFIPOINTER _I32 _I32 _I32);


	void lime_gl_set_multithreaded (bool enabled) {

		OpenGLBindings::SetMultiThreaded (enabled);

	}


	HL_PRIM void HL_NAME(hl_gl_set_multithreaded) (bool enabled) {

		OpenGLBindings::SetMultiThreaded (enabled);

	}

	DEFINE_PRIME1v (lime_gl_set_multithreaded);
	DEFINE_HL_PRIM (_VOID, hl_gl_set_multithreaded, _BOOL);

}


extern "C" int lime_opengl_register_prims () {

	return 0;

}
