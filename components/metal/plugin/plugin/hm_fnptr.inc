/*
 * Function pointers from render: visible function tables and function handles on a render pipeline state, and the
 * encoder's binding of a table. Included by HakiosMetalCA.m (once, after HakiosMetalRenderPipelineState) because the
 * classes here reach its statics; it is not a header.
 *
 * WHAT A CALLER DOES (RenderBox, SwiftUI's renderer in SpringBoard and iconservicesagent: the call sites of its
 * default.metallib's uber_fragment, read off the iOS 27 image):
 *
 *     table = [pipeline newVisibleFunctionTableWithDescriptor:{functionCount = 16} stage:MTLRenderStageFragment]
 *     for each function the table is to name, as it is first needed:
 *         pipeline = [pipeline newRenderPipelineStateWithAdditionalBinaryFunctions:{fragmentAdditionalBinaryFunctions =
 *                                                                                  [function]} error:]
 *         handle   = [pipeline functionHandleWithFunction:function stage:MTLRenderStageFragment]
 *         [table setFunction:handle atIndex:i]
 *     [encoder setFragmentVisibleFunctionTable:table atBufferIndex:8]
 *
 * and the shader (uber_fragment, behind its has_function_table constant) takes a function out of the table
 * (air.get_function_pointer_visible_function_table) and calls it. Adreno has no indirect call, so the mechanism is:
 *
 *   - the pipeline LINKS the functions (hm_linked_of: its descriptor's linked functions, then the additional binary
 *     functions it was derived with, each of them AIR), and the compiler lowers a call through a table to a switch over
 *     them (tools/mesa/air/air_intrinsics.c, function_table_op);
 *   - a function's HANDLE is its place in that order, plus one (zero is no function): handle k + 1 of the k-th function
 *     the pipeline links. A pipeline derived with more functions keeps every earlier number, because the new ones go
 *     last, so a handle taken from an earlier pipeline still names its function in the later one the table is drawn with;
 *   - the TABLE is a buffer of eight bytes an entry, the handle in the low word (setFunction:atIndex: writes it), which
 *     the shader reads as it reads any device buffer; the encoder binds it as the buffer it is.
 *
 * Off unless the device answers supportsFunctionPointersFromRender YES (metal_caps_set=supportsFunctionPointersFromRender=1):
 * the pipelines keep nothing then, and nothing here is asked.
 */

static BOOL
hm_fnptr_render_on(void)
{
	(void)hm_caps_active();
	return hm_caps_value.value[hm_caps_sel_supportsFunctionPointersFromRender] > 0;
}

/* what a handle is: the name and type of the function and the number the table holds for it */
@interface HakiosMetalFunctionHandle : NSObject {
	HakiosMetalDevice *_device;
	NSString *_name;
	MTLFunctionType _type;
	uint32_t _handle;
}
- (instancetype)initWithDevice:(HakiosMetalDevice *)device name:(NSString *)name type:(MTLFunctionType)type handle:(uint32_t)handle;
- (uint32_t)hakiosHandle;
@end

@implementation HakiosMetalFunctionHandle

+ (void)load
{
	hm_adopt(self, @protocol(MTLFunctionHandle), "MTLFunctionHandle");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithDevice:(HakiosMetalDevice *)device name:(NSString *)name type:(MTLFunctionType)type handle:(uint32_t)handle
{
	self = [super init];
	if (self != nil) {
		_device = [device retain];
		_name = [name copy];
		_type = type;
		_handle = handle;
	}
	return self;
}

- (void)dealloc
{
	[_device release];
	[_name release];
	[super dealloc];
}

- (MTLFunctionType)functionType { return _type; }
- (NSString *)name { return _name; }
- (id)device { return _device; }
- (uint32_t)hakiosHandle { return _handle; }

@end

/* A visible function table: a buffer of COUNT eight-byte entries, each the handle of the function it names (low word) or
 * zero. A buffer to the encoder and to the shader, so it is one (HakiosMetalBuffer: shared, write-combined memory the
 * processor writes and the GPU reads); what makes it a table is -setFunction:atIndex:. */
@interface HakiosMetalVisibleFunctionTable : HakiosMetalBuffer {
	NSUInteger _count;
	uint64_t _tableID;
}
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device count:(NSUInteger)count;
- (void)setFunction:(id)function atIndex:(NSUInteger)index;
- (void)setFunctions:(const id *)functions withRange:(NSRange)range;
@end

@implementation HakiosMetalVisibleFunctionTable

+ (void)load
{
	hm_adopt(self, @protocol(MTLVisibleFunctionTable), "MTLVisibleFunctionTable");
}

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device count:(NSUInteger)count
{
	self = [super initWithHakiosDevice:device length:count != 0 ? count * sizeof(uint64_t) : sizeof(uint64_t)];
	if (self != nil) {
		_count = count;
		_tableID = hm_next_resource_id();
		memset([self contents], 0, [self length]);
	}
	return self;
}

- (MTLResourceID)gpuResourceID
{
	MTLResourceID rid = { _tableID };

	return rid;
}

- (void)hakiosPut:(id)function atIndex:(NSUInteger)index
{
	uint32_t handle = 0;

	if (index >= _count) {
		hm_print("refused: fnptr: -setFunction:atIndex: %lu of a table of %lu entries\n", (unsigned long)index, (unsigned long)_count);
		return;
	}
	if (function != nil) {
		if (![function isKindOfClass:[HakiosMetalFunctionHandle class]]) {
			hm_print("refused: fnptr: the function handle at index %lu is a %s, not one of this device's; the entry stays empty\n",
				 (unsigned long)index, class_getName(object_getClass(function)));
		} else {
			handle = [(HakiosMetalFunctionHandle *)function hakiosHandle];
		}
	}
	((volatile uint64_t *)[self contents])[index] = handle;   /* the low word; the high one is zero */
	{
		static unsigned told;

		if (told++ < 16) {
			hm_print("fnptr: table %p entry %lu = handle %u (%s)\n", (void *)self, (unsigned long)index, handle,
				 function != nil ? [[function name] UTF8String] : "none");
		}
	}
}

- (void)setFunction:(id)function atIndex:(NSUInteger)index
{
	[self hakiosPut:function atIndex:index];
}

- (void)setFunctions:(const id *)functions withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self hakiosPut:functions[i] atIndex:range.location + i];
	}
}

@end

@implementation HakiosMetalRenderPipelineState (HakiosFnPtr)

- (void)hakiosKeepLinked:(NSArray *)order additional:(NSArray *)additional descriptor:(MTLRenderPipelineDescriptor *)descriptor
{
	[_hakiosLinked release];
	_hakiosLinked = [order copy];
	[_hakiosAdditional release];
	_hakiosAdditional = [additional copy];
	[_hakiosDescriptor release];
	_hakiosDescriptor = [descriptor copy];
}

/* The handle of FUNCTION on this pipeline: its place among the functions the pipeline links, plus one -- the function
 * itself, or one of its name (a function made again from the library by name is the same function). nil, as Metal's
 * answer, for one the pipeline does not link. */
- (id)functionHandleWithFunction:(id)function stage:(NSUInteger)stage
{
	NSUInteger at = NSNotFound;

	if (!hm_fnptr_render_on()) {
		/* (off: as before these methods existed -- the device says NO to supportsFunctionPointersFromRender, and a caller that asks anyway
		 * gets no handle) */
		HM_ONCE("refused: fnptr: -functionHandleWithFunction:stage: with supportsFunctionPointersFromRender off (metal_caps_set)\n");
		return nil;
	}

	for (NSUInteger i = 0; function != nil && i < [_hakiosLinked count] && at == NSNotFound; i++) {
		if ([_hakiosLinked objectAtIndex:i] == function) at = i;
	}
	for (NSUInteger i = 0; function != nil && i < [_hakiosLinked count] && at == NSNotFound; i++) {
		if ([[[_hakiosLinked objectAtIndex:i] name] isEqualToString:[function name]]) at = i;
	}
	if (at == NSNotFound) {
		hm_print("fnptr: %s: no function handle for %s (stage %lu): the pipeline links %lu functions, none of that name\n",
			 hakios_metal_program_name(_program), function != nil ? [[function name] UTF8String] : "nil", (unsigned long)stage,
			 (unsigned long)[_hakiosLinked count]);
		return nil;
	}
	{
		static unsigned told;

		if (told++ < 16) {
			hm_print("fnptr: %s: handle %lu of %lu for %s (stage %lu)\n", hakios_metal_program_name(_program), (unsigned long)at + 1,
				 (unsigned long)[_hakiosLinked count], [[function name] UTF8String], (unsigned long)stage);
		}
	}
	return [[[HakiosMetalFunctionHandle alloc] initWithDevice:_hakiosDevice name:[function name] type:[function functionType]
							    handle:(uint32_t)at + 1] autorelease];
}

- (id)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor stage:(NSUInteger)stage
{
	const NSUInteger count = descriptor != nil ? [descriptor functionCount] : 0;
	HakiosMetalVisibleFunctionTable *table;

	if (!hm_fnptr_render_on()) {
		HM_ONCE("refused: fnptr: -newVisibleFunctionTableWithDescriptor:stage: with supportsFunctionPointersFromRender off (metal_caps_set)\n");
		return nil;
	}
	if (count == 0 || count > 65536) {
		hm_print("refused: fnptr: a visible function table of %lu entries (stage %lu)\n", (unsigned long)count, (unsigned long)stage);
		return nil;
	}
	table = [[HakiosMetalVisibleFunctionTable alloc] initWithHakiosDevice:_hakiosDevice count:count];
	if (table != nil) {
		hm_print("fnptr: %s: a visible function table of %lu entries made (stage %lu), table %p\n", hakios_metal_program_name(_program),
			 (unsigned long)count, (unsigned long)stage, (void *)table);
	}
	return table;
}

/* The pipeline made again from the descriptor it was made from, with the additional binary functions it has already and
 * those of FUNCTIONS (a MTLRenderPipelineFunctionsDescriptor: vertex, fragment and tile arrays of MTLFunction) linked after
 * the descriptor's own, so that the numbers of the functions it links already stay what they were. */
- (id)newRenderPipelineStateWithAdditionalBinaryFunctions:(id)functions error:(NSError **)error
{
	NSMutableArray *all = [NSMutableArray arrayWithArray:_hakiosAdditional ?: @[]];
	const NSUInteger had = [all count];

	if (_hakiosDescriptor == nil) {
		return [_hakiosDevice hakiosRefuse:error what:"a render pipeline with additional binary functions"
					       why:@"this pipeline did not keep its descriptor (function pointers from render are off)"];
	}
	for (NSString *key in @[ @"vertexAdditionalBinaryFunctions", @"fragmentAdditionalBinaryFunctions" ]) {
		SEL sel = NSSelectorFromString(key);

		if (functions == nil || ![functions respondsToSelector:sel]) {
			continue;
		}
		for (id f in [functions performSelector:sel] ?: @[]) {
			BOOL have = NO;

			for (id g in all) {
				have = have || g == f || [[g name] isEqualToString:[f name]];
			}
			if (!have) [all addObject:f];
		}
	}
	hm_print("fnptr: %s: a pipeline with %lu more binary functions than its %lu\n", hakios_metal_program_name(_program),
		 (unsigned long)([all count] - had), (unsigned long)had);
	return [_hakiosDevice hakiosRenderPipelineTimed:_hakiosDescriptor additional:all error:error];
}

@end

/* the encoder binds a table as the buffer it is, at the buffer index the shader reads it at (air.visible_function_table,
 * [[buffer(n)]]): vertex tables in the vertex stage's buffers, fragment ones in the fragment's */
@interface HakiosMetalRenderCommandEncoder (HakiosFnPtr)
- (void)setVertexVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index;
- (void)setVertexVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range;
- (void)setFragmentVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index;
- (void)setFragmentVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range;
@end

@implementation HakiosMetalRenderCommandEncoder (HakiosFnPtr)

- (void)setVertexVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	[(id<MTLRenderCommandEncoder>)self setVertexBuffer:table offset:0 atIndex:index];
	if (table != nil) HM_ONCE("fnptr: a visible function table bound in the vertex stage at buffer %lu\n", (unsigned long)index);
}

- (void)setVertexVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setVertexVisibleFunctionTable:tables[i] atBufferIndex:range.location + i];
	}
}

- (void)setFragmentVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	[(id<MTLRenderCommandEncoder>)self setFragmentBuffer:table offset:0 atIndex:index];
	if (table != nil) HM_ONCE("fnptr: a visible function table bound in the fragment stage at buffer %lu\n", (unsigned long)index);
}

- (void)setFragmentVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentVisibleFunctionTable:tables[i] atBufferIndex:range.location + i];
	}
}

@end
