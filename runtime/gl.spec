# name ret args   (i 32-bit int/enum, f float, d double, p pointer, z sizeiptr/intptr; ret: v i s m)
# host:<name> = host function differs from the game's name
glActiveStencilFaceEXT v i es:skip
glActiveTexture v i
glAlphaFunc v i f es:skip
glBindBuffer v i i es:custom
glBindFramebufferEXT v i i es:glBindFramebuffer
glBindRenderbufferEXT v i i es:glBindRenderbuffer
glBindSampler v i i es:custom
glBindTexture v i i
glBlendColor v f f f f
glBlendEquation v i
glBlendEquationSeparate v i i
glBlendFunc v i i
glBlendFuncSeparate v i i i i
glBlitFramebufferEXT v i i i i i i i i i i es:die
glBufferData v i z p i es:custom
glBufferSubData v i z z p es:custom
glCheckFramebufferStatusEXT i i es:glCheckFramebufferStatus
glClear v i
glClearColor v f f f f
glClearDepth v d es:custom
glClearStencil v i
glClientActiveTexture v i es:skip
glColor4f v f f f f es:skip
glColorMask v i i i i
glColorPointer v i i i p es:skip
glCompressedTexImage2D v i i i i i i i p
glCompressedTexImage3D v i i i i i i i i p es:die
glCompressedTexSubImage3D v i i i i i i i i i i p es:die
glCopyTexSubImage2D v i i i i i i i i
glCullFace v i
glDeleteBuffers v i p es:custom
glDeleteFramebuffersEXT v i p es:glDeleteFramebuffers
glDeleteRenderbuffersEXT v i p es:glDeleteRenderbuffers
glDeleteSamplers v i p es:custom
glDeleteTextures v i p
glDepthBoundsEXT v d d es:skip
glDepthFunc v i
glDepthMask v i
glDisable v i es:custom
glDisableClientState v i es:skip
glDrawArrays v i i i
glDrawBuffer v i es:skip
glDrawBuffersARB v i p es:skip
glDrawElements v i i i p
glDrawRangeElements v i i i i i p es:custom
glEnable v i es:custom
glEnableClientState v i es:skip
glFramebufferRenderbufferEXT v i i i i es:glFramebufferRenderbuffer
glFramebufferTexture1DEXT v i i i i i es:die
glFramebufferTexture2DEXT v i i i i i es:glFramebufferTexture2D
glFramebufferTexture3DEXT v i i i i i i es:die
glFrontFace v i
glGenBuffers v i p
glGenFramebuffersEXT v i p es:glGenFramebuffers
glGenRenderbuffersEXT v i p es:glGenRenderbuffers
glGenSamplers v i p es:custom
glGenTextures v i p
glGenerateMipmapEXT v i es:glGenerateMipmap
glGetCompressedTexImage v i i p es:skip
glGetError i
glGetFloatv v i p
glGetFramebufferAttachmentParameterivEXT v i i i p es:glGetFramebufferAttachmentParameteriv
glGetRenderbufferParamaterivEXT v i i p host:glGetRenderbufferParameterivEXT es:glGetRenderbufferParameteriv
glGetIntegerv v i p
glGetString s i
glGetTexImage v i i i i p es:custom
glHint v i i es:custom
glIsFramebufferEXT i i es:glIsFramebuffer
glIsRenderbufferEXT i i es:glIsRenderbuffer
glLineWidth v f
glLoadIdentity v es:skip
glLoadMatrixf v p es:skip
glMapBuffer m i i
glMapBufferRange m i z z i
glMatrixMode v i es:skip
glOrtho v d d d d d d es:skip
glPixelStorei v i i es:custom
glPointSize v f es:skip
glPolygonMode v i i es:skip
glPolygonOffset v f f
glPrimitiveRestartIndexNV v i es:skip
glReadBuffer v i es:skip
glReadPixels v i i i i i i p
glRenderbufferStorageEXT v i i i i es:custom
glRenderbufferStorageMultisampleEXT v i i i i i es:die
glSamplerParameterf v i i f es:custom
glSamplerParameteri v i i i es:custom
glScissor v i i i i
glSecondaryColorPointer v i i i p es:skip
glShadeModel v i es:skip
glStencilFunc v i i i
glStencilFuncSeparate v i i i i
glStencilFuncSeparateATI v i i i i es:die
glStencilMask v i
glStencilMaskSeparate v i i
glStencilOp v i i i
glStencilOpSeparate v i i i i
glStencilOpSeparateATI v i i i i es:glStencilOpSeparate
glTexCoordPointer v i i i p es:skip
glTexEnvi v i i i es:skip
glTexImage2D v i i i i i i i i p es:custom
glTexImage3D v i i i i i i i i i p es:die
glTexParameterf v i i f es:custom
glTexParameterfv v i i p es:custom
glTexParameteri v i i i es:custom
glTexSubImage2D v i i i i i i i i p es:custom
glTexSubImage3D v i i i i i i i i i i p es:die
glUnmapBuffer i i
glVertexPointer v i i i p es:skip
glViewport v i i i i
