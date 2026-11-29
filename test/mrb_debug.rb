##
## Debug Test
##
## Debug.local_variable(s) look at the frame that calls them. The tests of a gem are compiled
## with mrbc -S: on mruby 4.0.0 and later the local variable names of such code lack the
## placeholder of the block slot (the case the code in mrb_debug.c works around), and on a
## fixed mruby they keep it. Both have to give the same answers.
##

def dbg_has?(str, key, val)
  str.include?("\"#{key}\" => \"#{val}\"") || str.include?("\"#{key}\"=>\"#{val}\"")
end

def dbg_var?(str, name, val, type)
  dbg_has?(str, 'name', name) && dbg_has?(str, 'value', val) && dbg_has?(str, 'type', type)
end

def dbg_count(str, sub)
  n = 0
  pos = 0
  while (i = str.index(sub, pos))
    n += 1
    pos = i + sub.size
  end
  n
end

# locals after the (anonymous) block slot
def dbg_after_slot(a)
  x = 42
  y = :sym
  [Debug.local_variable(:a), Debug.local_variable(:x), Debug.local_variable(:y),
   Debug.local_variable(:nothing)]
end

# no argument: the block slot comes right after self
def dbg_no_arg
  x = 1
  z = [1, 2]
  [Debug.local_variable(:x), Debug.local_variable(:z), Debug.local_variables]
end

# optional, rest, keyword and block parameters
def dbg_params(a, b = 2, *r, k: 3, &blk)
  x = 99
  [Debug.local_variable(:a), Debug.local_variable(:b), Debug.local_variable(:r),
   Debug.local_variable(:k), Debug.local_variable(:x)]
end

# a named block parameter is a copy placed after the block slot
def dbg_named_block(a, &blk)
  x = 5
  [Debug.local_variable(:a), Debug.local_variable(:blk), Debug.local_variable(:x)]
end

# anonymous rest and block parameters are not variables
def dbg_anonymous(*)
  z = 1
  Debug.local_variables
end

def dbg_boundary
  Debug.local_variable(:dbg_top_x)
end

class DbgClosure
  # the block given to define_method is a closure which reads the variables of this method
  def self.define(name)
    outer = 10
    other = :o
    define_method(name) do |*args|
      [Debug.local_variable(:outer), Debug.local_variable(:other),
       Debug.local_variable(:args), Debug.local_variable(:name), Debug.local_variables]
    end
  end
end

def dbg_nested(a)
  x = 1
  [1].map do |i|
    y = 2
    [2].map do |j|
      [Debug.local_variable(:j), Debug.local_variable(:y), Debug.local_variable(:x),
       Debug.local_variable(:a), Debug.local_variable(:i)]
    end
  end
end

def dbg_shadow
  v = 1
  [2].map do |v|
    [Debug.local_variable(:v), Debug.local_variables]
  end
end

def dbg_no_param_block
  [1].map do
    y = 7
    [Debug.local_variable(:y), Debug.local_variable(:outer_unused)]
  end
end

assert('Debug.local_variable reads the variables after the block slot') do
  r = dbg_after_slot(7)
  assert_true dbg_var?(r[0], 'a', '7', 'Integer')
  assert_true dbg_var?(r[1], 'x', '42', 'Integer')
  assert_true dbg_var?(r[2], 'y', ':sym', 'Symbol')
  assert_equal '{}', r[3]
end

assert('Debug.local_variable in a method without arguments') do
  r = dbg_no_arg
  assert_true dbg_var?(r[0], 'x', '1', 'Integer')
  assert_true dbg_var?(r[1], 'z', '[1, 2]', 'Array')
  assert_true r[2].include?('"x"')
  assert_true r[2].include?('"z"')
end

assert('Debug.local_variable with optional, rest, keyword and block parameters') do
  r = dbg_params(1)
  assert_true dbg_var?(r[0], 'a', '1', 'Integer')
  assert_true dbg_var?(r[1], 'b', '2', 'Integer')
  assert_true dbg_var?(r[2], 'r', '[]', 'Array')
  assert_true dbg_var?(r[3], 'k', '3', 'Integer')
  assert_true dbg_var?(r[4], 'x', '99', 'Integer')

  r = dbg_params(1, 5, 6, 7, k: 8)
  assert_true dbg_var?(r[1], 'b', '5', 'Integer')
  assert_true dbg_var?(r[2], 'r', '[6, 7]', 'Array')
  assert_true dbg_var?(r[3], 'k', '8', 'Integer')
  assert_true dbg_var?(r[4], 'x', '99', 'Integer')
end

assert('Debug.local_variable with a named block parameter') do
  r = dbg_named_block(3) { }
  assert_true dbg_var?(r[0], 'a', '3', 'Integer')
  assert_true dbg_has?(r[1], 'type', 'Proc')
  assert_true dbg_var?(r[2], 'x', '5', 'Integer')

  r = dbg_named_block(3)
  assert_true dbg_var?(r[1], 'blk', 'nil', 'NilClass')
  assert_true dbg_var?(r[2], 'x', '5', 'Integer')
end

assert('Debug.local_variables does not list anonymous parameters') do
  r = dbg_anonymous(1, 2)
  assert_true r.include?('"z"')
  assert_false r.include?('"*"')
  assert_false r.include?('"&"')
end

assert('Debug.local_variable does not see the locals outside of a method') do
  dbg_top_x = 1
  assert_equal '{}', dbg_boundary
  assert_equal 1, dbg_top_x
end

assert('Debug.local_variable in a block given to define_method reads the outer variables') do
  DbgClosure.define(:dbg_closure_method)
  r = DbgClosure.new.dbg_closure_method(1, 2)
  assert_true dbg_var?(r[0], 'outer', '10', 'Integer')
  assert_true dbg_var?(r[1], 'other', ':o', 'Symbol')
  assert_true dbg_var?(r[2], 'args', '[1, 2]', 'Array')
  assert_true dbg_var?(r[3], 'name', ':dbg_closure_method', 'Symbol')
  %w[args outer other name].each do |n|
    assert_equal 1, dbg_count(r[4], "\"#{n}\""), "#{n} is listed once"
  end

  r = DbgClosure.new.dbg_closure_method
  assert_true dbg_var?(r[2], 'args', '[]', 'Array')
  assert_true dbg_var?(r[0], 'outer', '10', 'Integer')
end

assert('Debug.local_variable in nested blocks') do
  r = dbg_nested(9)[0][0]
  assert_true dbg_var?(r[0], 'j', '2', 'Integer')
  assert_true dbg_var?(r[1], 'y', '2', 'Integer')
  assert_true dbg_var?(r[2], 'x', '1', 'Integer')
  assert_true dbg_var?(r[3], 'a', '9', 'Integer')
  assert_true dbg_var?(r[4], 'i', '1', 'Integer')
end

assert('Debug.local_variable prefers the inner variable of the same name') do
  r = dbg_shadow[0]
  assert_true dbg_var?(r[0], 'v', '2', 'Integer')
  assert_equal 1, dbg_count(r[1], '"v"')
end

assert('Debug.local_variable in a block without parameters') do
  r = dbg_no_param_block[0]
  assert_true dbg_var?(r[0], 'y', '7', 'Integer')
  assert_equal '{}', r[1]
end

##
## Debug.arm_cfunc_step / Debug.cfunc_target: step from a Ruby line into the C function it calls.
## The proxy arms it and the hook records the first method call of the line that is a C function.
## Arming and the call are on one line (`;`) because the next line disarms.
##

def dbg_ruby_target
  1
end

assert('Debug.cfunc_target is the C function the line calls') do
  Debug.arm_cfunc_step; "abc".length
  t = Debug.cfunc_target
  assert_equal 'String#length', t[0]
  assert_equal '0x', t[1][0, 2]
  assert_true t[1].size > 2
end

assert('Debug.cfunc_target follows send to the method it calls') do
  Debug.arm_cfunc_step; "abc".__send__(:length)
  assert_equal 'String#length', Debug.cfunc_target[0]
end

assert('Debug.cfunc_target follows send with a splat argument') do
  args = [:length]
  Debug.arm_cfunc_step; "abc".__send__(*args)
  assert_equal 'String#length', Debug.cfunc_target[0]
end

assert('Debug.cfunc_target stays nil when send with a splat calls a Ruby method') do
  args = [:dbg_ruby_target]
  Debug.arm_cfunc_step; __send__(*args)
  assert_nil Debug.cfunc_target
end

assert('Debug.cfunc_target stays nil when the line calls a Ruby method') do
  Debug.arm_cfunc_step; dbg_ruby_target
  assert_nil Debug.cfunc_target
end

assert('Debug.cfunc_target is the first C function only') do
  Debug.arm_cfunc_step; "abc".length; [1].first
  assert_equal 'String#length', Debug.cfunc_target[0]
end

assert('Debug.cfunc_target does not record the calls of Debug itself') do
  Debug.arm_cfunc_step; Debug.cfunc_target
  assert_nil Debug.cfunc_target
end

# a call without a receiver (SSEND): the receiver is self, not the register that takes the result
class DbgSelfSend < String
  def go
    Debug.arm_cfunc_step; length
  end

  def go_send
    Debug.arm_cfunc_step; __send__(:length)
  end

  def go_splat(*args)
    Debug.arm_cfunc_step; __send__(:length, *args)
  end
end

assert('Debug.cfunc_target uses self as the receiver of a call without receiver') do
  DbgSelfSend.new('abc').go
  assert_equal 'String#length', Debug.cfunc_target[0]
end

assert('Debug.cfunc_target uses self for __send__ without receiver') do
  DbgSelfSend.new('abc').go_send
  assert_equal 'String#length', Debug.cfunc_target[0]
  DbgSelfSend.new('abc').go_splat
  assert_equal 'String#length', Debug.cfunc_target[0]
end

##
## Debug.frame_count / Debug.frame: the call stack of the Ruby code. A frame is
## '["label","file","line"]'.
##

# a while loop: calls from a block would add the frames of the block and of the iterator
def dbg_frames
  n = Debug.frame_count
  frames = []
  i = 0
  while i < n
    frames.push Debug.frame(i)
    i += 1
  end
  frames
end

def dbg_frames_outer
  r = dbg_frames
  r
end

class DbgFrames
  def self.on_class
    r = dbg_frames
    r
  end

  def in_block
    r = nil
    [1].each { r = dbg_frames }
    r
  end
end

assert('Debug.frame gives the frames from the innermost one outward') do
  frames = dbg_frames_outer
  assert_true frames[0].include?('"Object#dbg_frames"')
  assert_true frames[1].include?('"Object#dbg_frames_outer"')
end

assert('Debug.frame names a class method and a block') do
  assert_true DbgFrames.on_class[1].include?('"DbgFrames.on_class"')

  frames = DbgFrames.new.in_block
  assert_true frames[1].include?('block in ')
  assert_true frames.any? { |frame| frame.include?('"DbgFrames#in_block"') }
end

assert('Debug.frame is nil outside of the stack') do
  assert_nil Debug.frame(-1)
  assert_nil Debug.frame(1000)
end
